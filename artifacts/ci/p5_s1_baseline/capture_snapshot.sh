#!/usr/bin/env bash
# P5-S1：冻结 Phase 5 起点（P0/T09+T14 之后）的关键源码快照。
#
# 用法：bash artifacts/ci/p5_s1_baseline/capture_snapshot.sh
# 写入：仅 artifacts/rollback/p5_s1_20261127/**（不写源码/CMake/build）。
#
# 快照口径（相对仓库根）：
#   src/include/replication/        （含 config.h）
#   src/replication/
#   src/bustub_replica/
#   src/include/bustub_replica/
#   tools/bustub-replica/
#   tools/replicationd/
#   scripts/linux/ci.sh
#   test/recovery/                  （相关 test）
#   test/replica/                   （相关 test）
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
SNAP="$ROOT/artifacts/rollback/p5_s1_20261127"
FILES="$SNAP/files"
LOGS="$SNAP/logs"
mkdir -p "$FILES" "$LOGS"

DIRS=(
  src/include/replication
  src/replication
  src/bustub_replica
  src/include/bustub_replica
  tools/bustub-replica
  tools/replicationd
  test/recovery
  test/replica
)
SINGLE_FILES=(
  scripts/linux/ci.sh
)

cd "$ROOT"
echo "root: $ROOT"
echo "snap: $SNAP"
{
  echo "== capture start: $(date '+%Y-%m-%d %H:%M:%S %z') =="
  echo "root: $ROOT"
  echo "snap: $SNAP"
} >"$LOGS/capture.log"

# 1) 复制目录（保留 mtime）
rm -rf "$FILES"
mkdir -p "$FILES"
for d in "${DIRS[@]}"; do
  [ -d "$d" ] || { echo "MISSING DIR: $d" >&2; exit 1; }
  mkdir -p "$FILES/$d"
  cp -a "$d"/. "$FILES/$d"/
  echo "copied dir  $d" >>"$LOGS/capture.log"
done

# 2) 复制单文件
for f in "${SINGLE_FILES[@]}"; do
  [ -f "$f" ] || { echo "MISSING FILE: $f" >&2; exit 1; }
  mkdir -p "$FILES/$(dirname "$f")"
  cp -p "$f" "$FILES/$f"
  echo "copied file $f" >>"$LOGS/capture.log"
done

# 3) SHA256SUMS（GNU sha256sum 格式，路径前缀 files/，可 -c 直接校验）
cd "$SNAP"
find files -type f -print | LC_ALL=C sort >"$LOGS/files.list"
xargs -d '\n' sha256sum <"$LOGS/files.list" >SHA256SUMS

# 4) FILELIST.tsv：relpath / bytes / mtime / sha256
# 注意：外层 read 用 fd 3，避免个别 coreutils shim 在管道里误读 stdin 导致循环提前结束。
: >FILELIST.tsv
printf 'relpath\tbytes\tmtime\tsha256\n' >>FILELIST.tsv
while IFS= read -r rel <&3; do
  bytes="$(stat -c '%s' "$rel")"
  mtime="$(stat -c '%y' "$rel")"
  line="$(sha256sum "$rel")"
  sum="${line%% *}"
  printf '%s\t%s\t%s\t%s\n' "${rel#files/}" "$bytes" "$mtime" "$sum" >>FILELIST.tsv
done 3<"$LOGS/files.list"

# 5) 计数与字节数
n_files="$(find files -type f | wc -l | tr -d ' ')"
n_bytes="$(find files -type f -printf '%s\n' | awk '{s+=$1} END {printf "%d", s}')"
{
  echo "files=$n_files"
  echo "bytes=$n_bytes"
  echo "dirs:"
  for d in "${DIRS[@]}"; do printf '  %-32s %s\n' "$d" "$(find "files/$d" -type f | wc -l | tr -d ' ')"; done
  for f in "${SINGLE_FILES[@]}"; do printf '  %-32s %s\n' "$f" "$(find "files/$f" -type f | wc -l | tr -d ' ')"; done
  echo "sha256sums_lines=$(wc -l <SHA256SUMS | tr -d ' ')"
  echo "filelist_lines=$(($(wc -l <FILELIST.tsv | tr -d ' ') - 1))"
} | tee -a "$LOGS/capture.log"

# 6) 立即校验快照自身
sha256sum -c SHA256SUMS >"$LOGS/verify_snapshot.log" 2>&1
ok="$(grep -c ': OK$' "$LOGS/verify_snapshot.log" || true)"
bad="$(grep -c ': FAILED$' "$LOGS/verify_snapshot.log" || true)"
echo "verify_snapshot: OK=$ok FAILED=$bad"
if [ "$bad" != "0" ]; then echo "SNAPSHOT VERIFY FAILED" >&2; exit 1; fi

# 7) 与工作区逐文件复核（冻结后无漂移；此刻必须全部一致）
: >"$LOGS/workspace_compare.log"
drift=0
while IFS= read -r rel <&3; do
  repo_rel="${rel#files/}"
  if ! cmp -s "$rel" "$ROOT/$repo_rel"; then
    echo "DRIFT $repo_rel" >>"$LOGS/workspace_compare.log"
    drift=$((drift + 1))
  fi
done 3<"$LOGS/files.list"
echo "workspace_compare: drift=$drift / $n_files" | tee -a "$LOGS/workspace_compare.log"
[ "$drift" = "0" ] || { echo "WORKSPACE DRIFT DETECTED" >&2; exit 1; }

echo "== capture done: $(date '+%Y-%m-%d %H:%M:%S %z') ==" | tee -a "$LOGS/capture.log"
