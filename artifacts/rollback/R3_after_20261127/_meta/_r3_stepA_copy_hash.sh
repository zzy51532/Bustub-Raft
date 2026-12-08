#!/usr/bin/env bash
# =============================================================================
# R3_after_20261127 基线生成 · Step A：捕获清单 + 复制 + 无漂移校验
# 作用域：只写 artifacts/rollback/R3_after_20261127/**，不写源码/CMake/build。
# 覆盖范围：与 R0b 相同的 13 个目录；排除 R0b 之后新增的两篇审计文档
#   docs/整合/18_Phase4终审.md、docs/整合/19_S4入口终审.md
#   → 227 文件 = R0b 226 + src/include/replication/client_messages.h
# =============================================================================
set -euo pipefail
export LANG=zh_CN.UTF-8

HERE=$(cd "$(dirname "$0")" && pwd)          # .../R3_after_20261127/_meta
BASE=$(cd "$HERE/.." && pwd)                 # .../R3_after_20261127
ROOT=$(cd "$BASE/../../.." && pwd)           # 仓库根目录
cd "$ROOT"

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
# R0b 之后新增的审计文档：不纳入回滚快照，副本另存 _meta/post_r0b_docs/
EXCLUDE_RE='^docs/整合/(18_Phase4终审|19_S4入口终审)\.md$'

date '+%Y-%m-%d %H:%M:%S %z' > "$HERE/start_ts.txt"

# ---- 1. 文件清单（排序 + 排除项） -----------------------------------------
{
  for d in "${DIRS[@]}"; do
    find "$d" -type f
  done | LC_ALL=C sort | grep -Ev "$EXCLUDE_RE"
} > "$HERE/filelist_paths.txt"

N_FILES=$(wc -l < "$HERE/filelist_paths.txt" | tr -d ' ')
if [ "$N_FILES" -ne 227 ]; then
  echo "FATAL: 期望 227 个文件，实际 $N_FILES（见 _meta/filelist_paths.txt）" >&2
  exit 1
fi

# ---- 2. 捕获 t0：逐文件 SHA256 / 字节数 / mtime ----------------------------
: > "$HERE/capture.tsv"
while IFS= read -r rel <&3; do
  sha=$(sha256sum "$rel" | cut -d' ' -f1)
  bytes=$(stat -c '%s' "$rel")
  mt=$(stat -c '%y' "$rel")
  printf '%s\t%s\t%s\t%s\n' "$rel" "$bytes" "$mt" "$sha" >> "$HERE/capture.tsv"
done 3< "$HERE/filelist_paths.txt"

# ---- 3. 复制到 files/（保留 mtime） --------------------------------------
rm -rf "$BASE/files"
mkdir -p "$BASE/files"
while IFS= read -r rel <&3; do
  parent=$(dirname "$rel")
  mkdir -p "$BASE/files/$parent"
  cp -p "$rel" "$BASE/files/$rel"
done 3< "$HERE/filelist_paths.txt"

# ---- 4. 校验：staging 与本轮捕获一致，且工作区未在复制窗口内漂移 ----------
: > "$HERE/driftA.tsv"
printf 'relpath\tcaptured_sha\tstaging_sha\tworkspace_sha\tstatus\n' >> "$HERE/driftA.tsv"
bad=0
while IFS=$'\t' read -r rel bytes mt sha <&3; do
  ssha=$(sha256sum "$BASE/files/$rel" | cut -d' ' -f1)
  wsha=$(sha256sum "$rel" | cut -d' ' -f1)
  st=OK
  if [ "$ssha" != "$sha" ]; then st=STAGING_MISMATCH; bad=1; fi
  if [ "$wsha" != "$sha" ]; then
    if [ "$st" = "OK" ]; then st=WORKSPACE_DRIFT; else st="$st+WORKSPACE_DRIFT"; fi
    bad=1
  fi
  if [ "$st" != "OK" ]; then
    printf '%s\t%s\t%s\t%s\t%s\n' "$rel" "$sha" "$ssha" "$wsha" "$st" >> "$HERE/driftA.tsv"
  fi
done 3< "$HERE/capture.tsv"

if [ "$bad" -ne 0 ]; then
  echo "FATAL: 复制窗口检测到并发写入/复制不一致，见 _meta/driftA.tsv" >&2
  exit 2
fi

date '+%Y-%m-%d %H:%M:%S %z' > "$HERE/hash_done_ts.txt"
echo "STEP A OK: $N_FILES 文件已捕获并复制到 files/，0 漂移"
