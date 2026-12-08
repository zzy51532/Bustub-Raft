#!/usr/bin/env bash
# =============================================================================
# R3_after_20261127 基线生成 · Step C：patches/ 落盘 + 正向/反向重放验证
#   - 收回/复制 b9.patch、t17f/*.patch、t02w_fix.diff（原件在 %TEMP% 的，落仓库）
#   - 生成 R0b_to_R3.full.patch（逐文件 diff -u，16 路径 = 15 修改 + 1 新增）
#   - 正向重放：R0b 副本 + patch → 与 R3_after files/ 227/227 逐字节一致
#   - 反向重放：R3_after 副本 + patch -R → 与 R0b files/ 226/226 逐字节一致
#   - b9 → t17f ×2 → t02w 链从 R0b 重放 → 与 R3_after 当前文件一致
# 作用域：只写 artifacts/rollback/**（R3_after/_meta、patches/）。
# =============================================================================
set -euo pipefail
export LANG=zh_CN.UTF-8

HERE=$(cd "$(dirname "$0")" && pwd)
BASE=$(cd "$HERE/.." && pwd)
ROOT=$(cd "$BASE/../../.." && pwd)
R0B="$ROOT/artifacts/rollback/R0b_20261127"
PATCHES="$ROOT/artifacts/rollback/patches"
FULL="$PATCHES/R0b_to_R3.full.patch"
WORK="$BASE/.patchreplay"
LOG="$HERE/patch_replay.log"
cd "$ROOT"

: > "$LOG"
say() { printf '%s\n' "$*" | tee -a "$LOG"; }

# ---- 1. 收回/复制已有补丁 -------------------------------------------------
mkdir -p "$PATCHES/t17f"
cp -p artifacts/ci/b9/b9.patch "$PATCHES/b9.patch"
cp -p artifacts/ci/t17f/snapshot_store_windows_retry.patch "$PATCHES/t17f/"
cp -p artifacts/ci/t17f/snapshot_state_test_per_process_tmpdir.patch "$PATCHES/t17f/"
if [ -f "$TEMP/t02w_backup/t02w_fix.diff" ]; then
  cp -p "$TEMP/t02w_backup/t02w_fix.diff" "$PATCHES/t02w_fix.diff"
  say "[collect] t02w_fix.diff 从 %TEMP%/t02w_backup 收回仓库"
else
  say "[collect] 警告：%TEMP%/t02w_backup/t02w_fix.diff 不存在，沿用已复制版本"
fi
say "[collect] b9.patch / t17f/*.patch / t02w_fix.diff 已落 artifacts/rollback/patches/"

# ---- 2. 生成 R0b_to_R3.full.patch（git diff --no-index，a/ b/ 前缀） ------
# 说明：本机 WinuxCmd 1.2.1 的 diff 在部分文件上会产生错位 hunk（实测不可用），
#       因此用 git diff --no-index 目录对目录生成，再以标准 a/ b/ 前缀落盘。
GEN="$WORK/gen"
rm -rf "$GEN"
mkdir -p "$GEN/a" "$GEN/b"
cp -a "$R0B/files/." "$GEN/a/"
cp -a "$BASE/files/." "$GEN/b/"
( cd "$GEN" && git diff --no-index --no-prefix a b || true ) > "$FULL"

# R0b 有而 R3 缺的路径（期望 0 个缺失）
missing=0
: > "$HERE/patch_missing.txt"
tail -n +2 "$R0B/FILELIST.tsv" > "$HERE/.r0b_filelist_nohdr.tsv"
while IFS=$'\t' read -r rel bytes mt sha <&3; do
  if [ ! -e "$BASE/files/$rel" ]; then
    printf '%s\n' "$rel" >> "$HERE/patch_missing.txt"
    missing=$((missing + 1))
  fi
done 3< "$HERE/.r0b_filelist_nohdr.tsv"
rm -f "$HERE/.r0b_filelist_nohdr.tsv"

# 变更集从文件清单独立复算（R3 清单逐文件与 R0b 比对）
changed=0
added=0
while IFS= read -r rel <&3; do
  old="$R0B/files/$rel"
  new="$BASE/files/$rel"
  if [ ! -e "$old" ]; then
    added=$((added + 1))
  elif ! cmp -s "$old" "$new"; then
    changed=$((changed + 1))
  fi
done 3< "$BASE/_meta/filelist_paths.txt"

hunks=$(grep -c '^diff --git ' "$FULL" || true)
say "[generate] R0b_to_R3.full.patch: changed=$changed added=$added missing=$missing file-sections=$hunks bytes=$(stat -c '%s' "$FULL")"
if [ "$changed" -ne 15 ] || [ "$added" -ne 1 ] || [ "$missing" -ne 0 ] || [ "$hunks" -ne 16 ]; then
  say "FATAL: 变更集与预期不符（期望 15 修改 + 1 新增 + 0 缺失 + 16 段）"
  exit 1
fi

# ---- 3. 正向重放（Windows git apply；权威 GNU patch 见 §7 WSL） ----------
rm -rf "$WORK"
mkdir -p "$WORK/fwd"
cp -a "$R0B/files/." "$WORK/fwd/"
( cd "$WORK/fwd" && git apply -p1 < "$FULL" ) > "$HERE/patch_fwd_apply.log" 2>&1
fwd_ok=0
fwd_bad=0
: > "$HERE/patch_fwd_bad.txt"
while IFS= read -r rel <&3; do
  if cmp -s "$WORK/fwd/$rel" "$BASE/files/$rel"; then
    fwd_ok=$((fwd_ok + 1))
  else
    printf '%s\n' "$rel" >> "$HERE/patch_fwd_bad.txt"
    fwd_bad=$((fwd_bad + 1))
  fi
done 3< "$BASE/_meta/filelist_paths.txt"
fwd_count=$(find "$WORK/fwd" -type f | wc -l | tr -d ' ')
say "[forward] git apply -p1：227/227 比对 ok=$fwd_ok bad=$fwd_bad；重放树文件数=$fwd_count（期望 227）"
if [ "$fwd_ok" -ne 227 ] || [ "$fwd_bad" -ne 0 ] || [ "$fwd_count" -ne 227 ]; then
  say "FATAL: 正向重放不一致"
  exit 2
fi

# WinuxCmd patch 的本地限制记录（不作为失败判据；以 git apply / GNU patch 为准）
mkdir -p "$WORK/fwd_winux"
cp -a "$R0B/files/." "$WORK/fwd_winux/"
( cd "$WORK/fwd_winux" && patch -p1 < "$FULL" ) > "$HERE/patch_fwd_winuxcmd.log" 2>&1 || true
winux_bad=0
: > "$HERE/patch_fwd_winuxcmd_bad.txt"
while IFS= read -r rel <&3; do
  if ! cmp -s "$WORK/fwd_winux/$rel" "$BASE/files/$rel"; then
    printf '%s\n' "$rel" >> "$HERE/patch_fwd_winuxcmd_bad.txt"
    winux_bad=$((winux_bad + 1))
  fi
done 3< "$BASE/_meta/filelist_paths.txt"
say "[forward] WinuxCmd patch 1.2.1 本地复算：bad=$winux_bad（CRLF 新文件/混合行尾限制，非补丁缺陷；见 §6.4）"

# ---- 4. 反向重放（Windows git apply -R） ---------------------------------
mkdir -p "$WORK/rev"
cp -a "$BASE/files/." "$WORK/rev/"
( cd "$WORK/rev" && git apply -R -p1 < "$FULL" ) > "$HERE/patch_rev_apply.log" 2>&1
rev_ok=0
rev_bad=0
: > "$HERE/patch_rev_bad.txt"
while IFS=$'\t' read -r rel bytes mt sha <&3; do
  if cmp -s "$WORK/rev/$rel" "$R0B/files/$rel"; then
    rev_ok=$((rev_ok + 1))
  else
    printf '%s\n' "$rel" >> "$HERE/patch_rev_bad.txt"
    rev_bad=$((rev_bad + 1))
  fi
done 3< <(tail -n +2 "$R0B/FILELIST.tsv")
rev_count=$(find "$WORK/rev" -type f | wc -l | tr -d ' ')
say "[reverse] git apply -R -p1：R0b 226/226 比对 ok=$rev_ok bad=$rev_bad；逆向树文件数=$rev_count（期望 226，新增文件被移除）"
if [ "$rev_ok" -ne 226 ] || [ "$rev_bad" -ne 0 ] || [ "$rev_count" -ne 226 ]; then
  say "FATAL: 反向重放不一致"
  exit 3
fi

# ---- 5. b9 → t17f → t02w 补丁链从 R0b 重放 --------------------------------
mkdir -p "$WORK/chain/src/replication" "$WORK/chain/test/recovery" "$WORK/chain/src/bustub_replica"
cp -p "$R0B/files/src/replication/snapshot_store.cpp" "$WORK/chain/src/replication/"
cp -p "$R0B/files/test/recovery/snapshot_state_test.cpp" "$WORK/chain/test/recovery/"
cp -p "$R0B/files/src/bustub_replica/sql_state_machine.cpp" "$WORK/chain/src/bustub_replica/"
(
  cd "$WORK/chain"
  patch -p1 < "$PATCHES/b9.patch"
  patch -p1 < "$PATCHES/t17f/snapshot_store_windows_retry.patch"
  patch -p1 < "$PATCHES/t17f/snapshot_state_test_per_process_tmpdir.patch"
  patch -p1 < "$PATCHES/t02w_fix.diff"
) > "$HERE/patch_chain_apply.log" 2>&1
chain_ok=0
# patch_chain_paths.txt 由本脚本维护（3 条路径）
cat > "$HERE/patch_chain_paths.txt" <<'EOF'
src/replication/snapshot_store.cpp
test/recovery/snapshot_state_test.cpp
src/bustub_replica/sql_state_machine.cpp
EOF
chain_ok=0
while IFS= read -r rel <&3; do
  a=$(sha256sum "$WORK/chain/$rel" | cut -d' ' -f1)
  b=$(sha256sum "$BASE/files/$rel" | cut -d' ' -f1)
  if [ "$a" = "$b" ]; then
    chain_ok=$((chain_ok + 1))
    say "[chain] OK  $rel  $a"
  else
    say "[chain] BAD $rel  got=$a want=$b"
  fi
done 3< "$HERE/patch_chain_paths.txt"
say "[chain] 重放结果：ok=$chain_ok/3"
if [ "$chain_ok" -ne 3 ]; then
  say "FATAL: 补丁链重放不一致"
  exit 4
fi

# ---- 5b. WSL GNU patch 权威重放（Linux 侧，GNU patch 2.8） ----------------
wsl_rc=0
wsl_status="SKIP(no wsl)"
if command -v wsl >/dev/null 2>&1; then
  WSL_ROOT="/mnt/c/${ROOT#/c/}"
  wsl -d Ubuntu -e bash "$WSL_ROOT/artifacts/rollback/R3_after_20261127/_meta/wsl_gnu_patch_replay.sh" \
      > "$HERE/wsl_patch_replay.log" 2>&1 || wsl_rc=$?
  wsl_summary=$(grep -E '\[wsl-gnu\] (RESULT|PASS|FAIL)' "$HERE/wsl_patch_replay.log" | tr '\n' ' ' || true)
  say "[wsl-gnu] rc=$wsl_rc  $wsl_summary"
  if [ "$wsl_rc" -ne 0 ]; then
    say "FATAL: WSL GNU patch 重放不一致（见 _meta/wsl_patch_replay.log）"
    exit 5
  fi
  wsl_status="PASS(forward 227/227, reverse 226/226)"
else
  say "[wsl-gnu] 未检测到 wsl 命令，跳过 Linux 侧 GNU patch 重放"
fi

# ---- 6. 落盘计数 + 清理临时树 --------------------------------------------
{
  echo "full_patch_changed=$changed"
  echo "full_patch_added=$added"
  echo "full_patch_sections=$hunks"
  echo "full_patch_bytes=$(stat -c '%s' "$FULL")"
  echo "forward_git_apply_ok=$fwd_ok/227"
  echo "reverse_git_apply_ok=$rev_ok/226"
  echo "forward_winuxcmd_patch_bad=$winux_bad"
  echo "chain_ok=$chain_ok/3"
  echo "wsl_gnu_patch=$wsl_status"
  echo "patch_replay_ts=$(date '+%Y-%m-%d %H:%M:%S %z')"
} > "$HERE/patch_counts.env"
rm -rf "$WORK"

say "STEP C OK: full.patch 16 段；git apply 正向 227/227、反向 226/226；WSL GNU patch $wsl_status；b9/t17f/t02w 链 3/3（WinuxCmd patch 限制 bad=$winux_bad，已登记）"
