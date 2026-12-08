#!/usr/bin/env bash
# P2-5b 扩展回滚点：在已冻结 4 文件基础上，加入另外 6 个既有红 + disk_format 基线。
# 依据：P2-0 REPORT §7.2/§8 —— P1-4 时代既有的 10 个 format 红均归 P2-5b；
#       其中 wal_log.h/.cpp 属 disk 25，需按先例定向重基线 2 条 sha256。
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
EXTRA=(
  scripts/linux/format_baseline.txt
  scripts/linux/ci.sh
  artifacts/ci/p5_s1_baseline/disk_format.sha256
)

mkdir -p "$B/_meta/evidence"

# 1) 冻结其余 6 个源文件 + disk_format（4 文件/基线/ci.sh 已在 setup_backup.sh 冻结）
for f in "${FILES10[@]}" "${EXTRA[@]}"; do
  mkdir -p "$B/files/$(dirname "$f")"
  if [ ! -f "$B/files/$f" ] || [ "$f" = "artifacts/ci/p5_s1_baseline/disk_format.sha256" ]; then
    cp -p "$f" "$B/files/$f"
  fi
done

# 2) 重建完整性清单
( cd "$B" && find files -type f | sort | while read -r f; do sha256sum "$f"; done > SHA256SUMS )
( cd "$B" && find files -type f | sort | while read -r f; do
    printf '%s\t%s\t%s\n' "$f" "$(wc -c <"$f" | tr -d ' ')" "$(sha256sum "$f" | awk '{print $1}')"
  done > FILELIST.tsv )

# 3) 改前哈希/行数（10 个源文件）
sha256sum "${FILES10[@]}" > "$EV/before_format_10.sha256"
wc -l "${FILES10[@]}" > "$EV/before_lines_10.txt"

# 4) 纯格式自证脚本（复用 P2-0 同口径实现）
cp -p "$ROOT/artifacts/rollback/P2_B0_20261202/_meta/check_pure_format.py" \
      "$B/_meta/check_pure_format.py"

# 5) 改前 format 状态（全 scope + --files 10；预期 rc=1 红 10 个）
set +e
bash scripts/linux/format_check.sh --files "${FILES10[@]}" > "$EV/format_check_files_10_before.log" 2>&1
echo "[before] format_check.sh --files(10) rc=$?" | tee -a "$EV/format_check_files_10_before.log"
bash scripts/linux/format_check.sh > "$EV/format_check_full_before.log" 2>&1
echo "[before] format_check.sh full rc=$?" | tee -a "$EV/format_check_full_before.log"
set -e

echo
echo "== 回滚点文件数 =="
wc -l < "$B/FILELIST.tsv"
echo "== 改前 10 文件哈希 =="
cat "$EV/before_format_10.sha256"
echo
echo "== disk_format 改前 2 条 =="
grep -nE 'wal_log\.(h|cpp)' artifacts/ci/p5_s1_baseline/disk_format.sha256
echo
echo "== format 全 scope 改前红名单 =="
sed -n '/FAILED/,/修复：/p' "$EV/format_check_full_before.log" | grep -E '^  src/|^  test/' | tee "$EV/format_redlist_before_10.txt"
echo
echo "[extend_backup] DONE"
