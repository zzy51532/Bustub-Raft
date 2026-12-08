#!/usr/bin/env bash
# =============================================================================
# R3_after_20261127 基线生成 · Step B：SHA256SUMS / FILELIST / guard / 漂移 / dry-run
# 作用域：只写 artifacts/rollback/R3_after_20261127/**。
# =============================================================================
set -euo pipefail
export LANG=zh_CN.UTF-8

HERE=$(cd "$(dirname "$0")" && pwd)
BASE=$(cd "$HERE/.." && pwd)
ROOT=$(cd "$BASE/../../.." && pwd)
cd "$ROOT"

N_FILES=$(wc -l < "$HERE/filelist_paths.txt" | tr -d ' ')

DIRS=(
  "src/include/replication"
  "src/replication"
  "src/bustub_replica"
  "src/include/bustub_replica"
  "tools"
  "test/replica"
  "test/recovery"
  "src/catalog"
  "src/storage/table"
  "src/storage/index"
  "src/concurrency"
  "scripts/linux"
  "docs/整合"
)

# ---- 1. SHA256SUMS（227 行，路径前缀 files/，供 sha256sum -c 直接使用） ----
( cd "$BASE" && while IFS= read -r rel <&3; do sha256sum "files/$rel"; done 3< "$HERE/filelist_paths.txt" ) \
  > "$BASE/SHA256SUMS"

# ---- 2. 基线自校验 --------------------------------------------------------
( cd "$BASE" && sha256sum -c SHA256SUMS ) > "$HERE/verify_self.log" 2>&1
OK=$(grep -c 'OK$' "$HERE/verify_self.log" || true)
FAILED=$(grep -c 'FAILED' "$HERE/verify_self.log" || true)

# ---- 3. FILELIST.tsv（仓库相对路径 / 字节 / mtime / SHA256） --------------
{
  printf 'relpath\tbytes\tmtime\tsha256\n'
  while IFS= read -r rel <&3; do
    f="$BASE/files/$rel"
    sha=$(sha256sum "$f" | cut -d' ' -f1)
    bytes=$(stat -c '%s' "$f")
    mt=$(stat -c '%y' "$f")
    printf '%s\t%s\t%s\t%s\n' "$rel" "$bytes" "$mt" "$sha"
  done 3< "$HERE/filelist_paths.txt"
} > "$BASE/FILELIST.tsv"

# —— 目录计数（13 行，便于与 R0b §1.2 对账） ——
{
  printf 'dir\tfiles\tbytes\tnote\n'
  total=0
  total_bytes_sum=0
  for d in "${DIRS[@]}"; do
    cnt=0
    bytes=0
    while IFS= read -r rel <&3; do
      cnt=$((cnt + 1))
      sz=$(stat -c '%s' "$BASE/files/$rel")
      bytes=$((bytes + sz))
    done 3< <(grep -E "^${d}/" "$HERE/filelist_paths.txt")
    total=$((total + cnt))
    total_bytes_sum=$((total_bytes_sum + bytes))
    printf '%s\t%s\t%s\t%s\n' "$d" "$cnt" "$bytes" "R3_after"
  done
  printf 'TOTAL\t%s\t%s\tfiles/\n' "$total" "$total_bytes_sum"
} > "$HERE/dir_counts.tsv"

# ---- 4. guard 哈希（R0b §5.1 同口径：18 个 CMakeLists + third_party 树） --
GUARD_CMAKE=(
  "CMakeLists.txt"
  "src/CMakeLists.txt"
  "src/binder/CMakeLists.txt"
  "src/binder/statement/CMakeLists.txt"
  "src/buffer/CMakeLists.txt"
  "src/common/CMakeLists.txt"
  "src/container/CMakeLists.txt"
  "src/container/disk/hash/CMakeLists.txt"
  "src/execution/CMakeLists.txt"
  "src/optimizer/CMakeLists.txt"
  "src/planner/CMakeLists.txt"
  "src/primer/CMakeLists.txt"
  "src/recovery/CMakeLists.txt"
  "src/storage/CMakeLists.txt"
  "src/storage/disk/CMakeLists.txt"
  "src/storage/page/CMakeLists.txt"
  "src/type/CMakeLists.txt"
  "test/CMakeLists.txt"
)
guard_tsv() {
  local out=$1
  {
    printf 'relpath\tbytes\tsha256\n'
    for f in "${GUARD_CMAKE[@]}"; do
      printf '%s\t%s\t%s\n' "$f" "$(stat -c '%s' "$f")" "$(sha256sum "$f" | cut -d' ' -f1)"
    done
  } > "$out"
}
guard_tsv "$HERE/guard_before.tsv"
third_party_digest() {
  find third_party -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -d' ' -f1
}
{
  echo "third_party_files=$(find third_party -type f | wc -l | tr -d ' ')"
  echo "third_party_digest=$(third_party_digest)"
} > "$HERE/third_party_before.txt"

# ---- 5. 工作区漂移复核（t1） ---------------------------------------------
: > "$HERE/drift.tsv"
printf 'relpath\tcaptured_sha\tcurrent_sha\tstatus\tcurrent_mtime\n' >> "$HERE/drift.tsv"
drift=0
while IFS=$'\t' read -r rel bytes mt sha <&3; do
  cur=$(sha256sum "$rel" | cut -d' ' -f1)
  if [ "$cur" != "$sha" ]; then
    printf '%s\t%s\t%s\tDRIFT\t%s\n' "$rel" "$sha" "$cur" "$(stat -c '%y' "$rel")" >> "$HERE/drift.tsv"
    drift=$((drift + 1))
  fi
done 3< "$HERE/capture.tsv"

# ---- 6. 恢复 dry-run：复制到 .dryrun_restore + sha256sum -c --------------
DRY="$BASE/.dryrun_restore"
rm -rf "$DRY"
mkdir -p "$DRY"
cp -a "$BASE/files/." "$DRY/"
( cd "$DRY" && sed 's#  files/#  #' ../SHA256SUMS | sha256sum -c ) > "$HERE/dryrun_restored.log" 2>&1
DRY_OK=$(grep -c 'OK$' "$HERE/dryrun_restored.log" || true)
DRY_FAILED=$(grep -c 'FAILED' "$HERE/dryrun_restored.log" || true)

# ---- 7. 恢复后与工作区比对（13 目录 diff -r + 逐文件 diff -q） -----------
: > "$HERE/dryrun_diff.raw.log"
: > "$HERE/dryrun_diff.log"
dirs_with_diff=0
for d in "${DIRS[@]}"; do
  out=$(diff -r "$DRY/$d" "$d" 2>&1) && rc=0 || rc=$?
  if [ -n "$out" ]; then printf '%s\n' "$out" >> "$HERE/dryrun_diff.raw.log"; fi
  # WinuxCmd diff -r 对相同文件也打印 "diff diff -r ..." 头行；真实差异以 rc / Only in / hunk 为准
  real=$(printf '%s\n' "$out" | grep -E '^(Only in |[0-9,]+[acd][0-9,]+|< |> |--- |\+\+\+ |@@ )' || true)
  if [ "$rc" -ne 0 ] || [ -n "$real" ]; then
    dirs_with_diff=$((dirs_with_diff + 1))
    {
      echo "### DIR $d (raw rc=$rc)"
      if [ -n "$real" ]; then printf '%s\n' "$real"; else echo "(仅 WinuxCmd 头行, 无真实差异)"; fi
    } >> "$HERE/dryrun_diff.log"
  fi
done

# 逐文件 diff -q：期望 227/227 一致
: > "$HERE/dryrun_filecomp.log"
file_diff=0
while IFS= read -r rel <&3; do
  if ! cmp -s "$DRY/$rel" "$rel"; then
    echo "DIFF $rel" >> "$HERE/dryrun_filecomp.log"
    file_diff=$((file_diff + 1))
  fi
done 3< "$HERE/filelist_paths.txt"

# ---- 8. 计数落盘 ----------------------------------------------------------
TOTAL_BYTES=$(awk -F'\t' 'NR>0 && $2 ~ /^[0-9]+$/ {s+=$2} END {print s+0}' "$HERE/capture.tsv")
{
  echo "files=$N_FILES"
  echo "total_bytes=$TOTAL_BYTES"
  echo "self_ok=$OK"
  echo "self_failed=$FAILED"
  echo "restored_ok=$DRY_OK"
  echo "restored_failed=$DRY_FAILED"
  echo "dryrun_dirs=13"
  echo "dryrun_dirs_with_diff=$dirs_with_diff"
  echo "dryrun_file_diff=$file_diff"
  echo "workspace_drift=$drift"
  echo "guard_cmake=${#GUARD_CMAKE[@]}"
  echo "workspace_mtime_guard=$(date '+%Y-%m-%d %H:%M:%S %z')"
} > "$HERE/counts.env"

# ---- 9. after guard 复算 --------------------------------------------------
guard_tsv "$HERE/guard_after.tsv"
if diff -q "$HERE/guard_before.tsv" "$HERE/guard_after.tsv" > /dev/null 2>&1; then
  echo "guard_stable=yes" >> "$HERE/counts.env"
else
  echo "guard_stable=NO" >> "$HERE/counts.env"
fi
{
  echo "third_party_files_after=$(find third_party -type f | wc -l | tr -d ' ')"
  echo "third_party_digest_after=$(third_party_digest)"
} > "$HERE/third_party_after.txt"

# ---- 10. 清理 dry-run 临时树（证据保留在日志中） -------------------------
rm -rf "$DRY"

echo "STEP B OK: self=$OK/$FAILED restored=$DRY_OK/$DRY_FAILED file_diff=$file_diff drift=$drift dirs_with_diff=$dirs_with_diff"
