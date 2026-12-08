#!/usr/bin/env bash
# P0-4：生成 `dir1_c0_to_p0.patch`（方向一 C0 基线 -> P0 收口后当前树的 unified diff）。
#
# 上游：docs/整合/37 §2 P0-4；before 基线 artifacts/rollback/dir1_c0_20261128/；
#       after 基线 artifacts/rollback/p0_after_20261129/。
#
# 口径（按 P0-4 任务文字）：
#   - diff 只覆盖 **C0 基线存在的 66 个文件**（以 files/ 下的内容为 before）；
#   - C0 基线之后新增、且已由 after 基线收录的文件不写进 patch，单列 `*.NEWFILES.tsv`
#     （patch 无法表达"基线不存在"的 before 内容；它们由 after 基线整文件恢复）；
#   - 逐文件记录 same/changed 与 sha256；缺失（基线有、当前无）必须为 0，新增（patch 作用域内）
#     必须为 0 —— 也就是 "0 缺失 / 0 新增"。
#
# 依赖：WSL/Linux GNU diff + sha256sum（Windows winuxcmd 移植版 diff 输出格式不同，不用于生成 patch）。
# 只写 artifacts/rollback/patches/ 下本 patch 的配套文件；不写源码/build。
#
# 用法：
#   bash artifacts/rollback/patches/generate_dir1_c0_to_p0.sh
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/../../.." && pwd)"
C0="$REPO/artifacts/rollback/dir1_c0_20261128"
AFTER="$REPO/artifacts/rollback/p0_after_20261129"
OUT="$SCRIPT_DIR/dir1_c0_to_p0.patch"
OUT_LIST="$SCRIPT_DIR/dir1_c0_to_p0.FILELIST.tsv"
OUT_NEW="$SCRIPT_DIR/dir1_c0_to_p0.NEWFILES.tsv"
WORK="$(mktemp -d /tmp/p0_patch_gen.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

fail() { echo "[patch] FATAL: $*" >&2; exit 1; }

[[ -f "$C0/FILELIST.tsv" ]] || fail "C0 基线缺失: $C0"
[[ -f "$AFTER/SHA256SUMS" ]] || fail "after 基线缺失: $AFTER（先跑 baseline.py capture）"

# ── 1. 取 C0 66 文件清单（去掉 files/ 前缀） ────────────────────────────────
awk -F'\t' 'NR>1 && $1!="" {sub(/^files\//,"",$1); print $1}' "$C0/FILELIST.tsv" > "$WORK/c0_paths.txt"
mapfile -t PATHS < "$WORK/c0_paths.txt"
[[ "${#PATHS[@]}" -eq 66 ]] || fail "C0 文件数不是 66（${#PATHS[@]}）"

# ── 2. 逐文件状态（缺失 / 相同 / 改变）与 sha256 ────────────────────────────
printf 'status\tpath\tbytes\tbase_sha256\tcurrent_sha256\thunks\n' > "$OUT_LIST"
MISSING=0
SAME=0
CHANGED=0
NEW_IN_SCOPE=0
for rel in "${PATHS[@]}"; do
  base="$C0/files/$rel"
  cur="$REPO/$rel"
  if [[ ! -f "$cur" ]]; then
    echo "[patch] MISSING（基线有、当前无）: $rel"
    MISSING=$((MISSING + 1))
    continue
  fi
  if [[ ! -f "$base" ]]; then
    echo "[patch] ADDED（基线无、当前有，patch 作用域内）: $rel"
    NEW_IN_SCOPE=$((NEW_IN_SCOPE + 1))
    continue
  fi
  bsha=$(sha256sum "$base" | awk '{print $1}')
  csha=$(sha256sum "$cur" | awk '{print $1}')
  if [[ "$bsha" == "$csha" ]]; then
    SAME=$((SAME + 1))
    printf 'same\t%s\t%s\t%s\t%s\t0\n' "$rel" "$(stat -c %s "$cur")" "$bsha" "$csha" >> "$OUT_LIST"
  else
    CHANGED=$((CHANGED + 1))
    diff -u --label "a/$rel" --label "b/$rel" "$base" "$cur" > "$WORK/section.diff"
    hunks=$(grep -c '^@@' "$WORK/section.diff" || true)
    printf 'changed\t%s\t%s\t%s\t%s\t%s\n' "$rel" "$(stat -c %s "$cur")" "$bsha" "$csha" "$hunks" >> "$OUT_LIST"
  fi
done

[[ "$MISSING" -eq 0 ]] || fail "有 ${MISSING} 个基线文件在当前树缺失（应为 0）"
[[ "$NEW_IN_SCOPE" -eq 0 ]] || fail "patch 作用域内出现 ${NEW_IN_SCOPE} 个基线外文件（应为 0）"

# ── 3. 新增文件清单（after 基线 - C0 66；不进 patch，由 after 基线整文件恢复）──
awk '{
  path=$0
  sub(/^[0-9a-f]+  /, "", path)     # 去掉 "sha  " 前缀（GNU sha256sum 两空格分隔）
  sub(/^files\//, "", path)          # 去掉基线目录前缀 files/
  print path "\t" $1
}' "$AFTER/SHA256SUMS" | sort > "$WORK/after_paths.tsv"
awk -F'\t' 'NR>1 {sub(/^files\//,"",$1); print $1}' "$C0/FILELIST.tsv" | sort > "$WORK/c0_sorted.txt"
awk -F'\t' 'NR==FNR {base[$1]=1; next} !($1 in base)' "$WORK/c0_sorted.txt" "$WORK/after_paths.tsv" \
  | sort > "$WORK/new_paths.tsv"
NEW_COUNT=$(wc -l < "$WORK/new_paths.tsv")

# 分组归属（GROUPS.tsv 里一个文件可能属于多组，合并成逗号分隔）
printf 'path\tsha256\tgroups(来源)\n' > "$OUT_NEW"
while IFS=$'\t' read -r rel hash; do
  groups=$(awk -F'\t' -v p="$rel" '$2==p {printf "%s%s", (n++?",":""), $1}' "$AFTER/GROUPS.tsv")
  printf '%s\t%s\t%s\n' "$rel" "$hash" "$groups" >> "$OUT_NEW"
done < "$WORK/new_paths.tsv"

# ── 4. 生成 patch ───────────────────────────────────────────────────────────
{
  echo "# dir1 C0 -> P0 unified diff（P0-4）"
  echo "#"
  echo "# before: artifacts/rollback/dir1_c0_20261128/files（方向一 C0 只读基线，66 文件）"
  echo "# after : 当前工作区（P0-1..P0-6 收口后的树；after 基线 artifacts/rollback/p0_after_20261129/）"
  echo "# 生成 : $(date '+%Y-%m-%d %H:%M:%S %z')  生成器: artifacts/rollback/patches/generate_dir1_c0_to_p0.sh"
  echo "# 作用域: C0 基线存在的 66 个文件；不存在于基线的新增文件见 dir1_c0_to_p0.NEWFILES.tsv"
  echo "# 对账 : 基线 66 = same(${SAME}) + changed(${CHANGED})，缺失 0，作用域内新增 0；"
  echo "#        基线外新增（不写入本 patch）${NEW_COUNT} 个，见 NEWFILES.tsv。"
  echo "# 应用 : cd <C0 展开的树> && patch -p1 < dir1_c0_to_p0.patch   （反向: patch -R -p1）"
  echo "# 说明 : 只改文件内容与行尾（含 CRLF->LF 的真实差异），不重命名/不删除文件；"
  echo "#        基线内容来自 files/，当前内容来自工作区，二者逐字节比较后生成。"
  echo ""
  for rel in "${PATHS[@]}"; do
    base="$C0/files/$rel"
    cur="$REPO/$rel"
    [[ -f "$base" && -f "$cur" ]] || continue
    if ! cmp -s "$base" "$cur"; then
      echo "diff -u a/$rel b/$rel"
      diff -u --label "a/$rel" --label "b/$rel" "$base" "$cur"
    fi
  done
} > "$OUT"

# patch 结构自检：每个 changed 文件恰好一个 `--- a/` 段；hunk 数与 FILELIST 一致
PATCH_FILES=$(grep -c '^--- a/' "$OUT" || true)
PATCH_HUNKS=$(grep -c '^@@' "$OUT" || true)
LIST_HUNKS=$(awk -F'\t' 'NR>1 {s+=$6} END {print s+0}' "$OUT_LIST")
[[ "$PATCH_FILES" -eq "$CHANGED" ]] || fail "patch 段数 ${PATCH_FILES} != changed 文件数 ${CHANGED}"
[[ "$PATCH_HUNKS" -eq "$LIST_HUNKS" ]] || fail "patch hunk 数 ${PATCH_HUNKS} != FILELIST hunk 数 ${LIST_HUNKS}"

# 机器校验清单（新文件，不覆盖 patches/SHA256SUMS 既有证据）
(
  cd "$SCRIPT_DIR" || exit 1
  sha256sum "dir1_c0_to_p0.patch" "dir1_c0_to_p0.FILELIST.tsv" "dir1_c0_to_p0.NEWFILES.tsv" \
    > "dir1_c0_to_p0.SHA256SUMS"
)

echo "[patch] baseline_files=66 same=${SAME} changed=${CHANGED} missing=0 added_in_scope=0 new_out_of_scope=${NEW_COUNT}"
echo "[patch] patch_sha256=$(sha256sum "$OUT" | awk '{print $1}')"
echo "[patch] patch_bytes=$(stat -c %s "$OUT") patch_lines=$(wc -l < "$OUT") hunks=${PATCH_HUNKS}"
echo "[patch] wrote: $OUT"
echo "[patch] wrote: $OUT_LIST"
echo "[patch] wrote: $OUT_NEW"
