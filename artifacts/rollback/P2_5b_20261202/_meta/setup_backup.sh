#!/usr/bin/env bash
# P2-5b 回滚点建立 + 改前证据采集（WSL 内执行；仓库根目录自动推导）。
# 用法（WSL）：bash artifacts/rollback/P2_5b_20261202/_meta/setup_backup.sh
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
)
EXTRA=(
  scripts/linux/format_baseline.txt
  scripts/linux/ci.sh
)

mkdir -p "$B/files/src/include/bustub_replica" "$B/files/scripts/linux" "$EV/diffs" "$EV/before"

# 1) 冻结 6 个文件（4 源文件 + format 基线 + ci.sh）
for f in "${FILES[@]}" "${EXTRA[@]}"; do
  mkdir -p "$B/files/$(dirname "$f")"
  cp -p "$f" "$B/files/$f"
done

# 2) 备份完整性清单（路径相对回滚点根目录）
( cd "$B" && find files -type f | sort | while read -r f; do sha256sum "$f"; done > SHA256SUMS )
( cd "$B" && find files -type f | sort | while read -r f; do
    printf '%s\t%s\t%s\n' "$f" "$(wc -c <"$f" | tr -d ' ')" "$(sha256sum "$f" | awk '{print $1}')"
  done > FILELIST.tsv )

# 3) 改前哈希/行数（4 个待格式化文件）
sha256sum "${FILES[@]}" > "$EV/before_format_4.sha256"
wc -l "${FILES[@]}" > "$EV/before_lines_4.txt"
for f in "${FILES[@]}"; do
  echo "== $f =="
  cat "$EV/before_format_4.sha256" | grep -F "$f"
  grep -F "$f" "$EV/before_lines_4.txt"
done

# 4) 改前 format 状态（--files 与全 scope 各一次；预期 rc=1 红）
set +e
bash scripts/linux/format_check.sh --files "${FILES[@]}" > "$EV/format_check_files_before.log" 2>&1
echo "[before] format_check.sh --files rc=$?" | tee -a "$EV/format_check_files_before.log"
bash scripts/linux/format_check.sh > "$EV/format_check_full_before.log" 2>&1
echo "[before] format_check.sh full rc=$?" | tee -a "$EV/format_check_full_before.log"
set -e

echo
echo "== baseline 行快照（4 条） =="
grep -nE 'archive_coordinator\.h|replica_app\.h|replica_archive_service\.h|replica_builder\.h' scripts/linux/format_baseline.txt | tee "$EV/baseline_4lines_before.txt"
echo
echo "== baseline 计数（before） =="
awk '!/^#/ && NF>=3 {n++; if ($1=="clean") c++; else if ($1=="debt") d++} END {printf "entries=%d clean=%d debt=%d\n", n, c, d}' scripts/linux/format_baseline.txt | tee "$EV/baseline_counts_before.txt"
echo
echo "== before 红名单（全 scope） =="
sed -n '/FAILED/,/修复：/p' "$EV/format_check_full_before.log" | grep -E '^  src/|^  test/' || true
echo
echo "[setup_backup] DONE"
