#!/usr/bin/env bash
# =============================================================================
# R3_after_20261127 · WSL GNU patch 重放验证（权威：Linux / GNU patch 2.8）
#   fwd：R0b files/ + R0b_to_R3.full.patch  → 应与 R3_after/files 227/227 一致
#   rev：R3_after files/ + patch -R          → 应与 R0b/files 226/226 一致
# 由 Windows 侧 _r3_stepC_patches_replay.sh 通过 wsl 调用；只写 /tmp 与 stdout。
# =============================================================================
set -euo pipefail
REPO=/mnt/c/Users/Administrator/Desktop/bustub-master
R0B="$REPO/artifacts/rollback/R0b_20261127"
R3="$REPO/artifacts/rollback/R3_after_20261127"
FULL="$REPO/artifacts/rollback/patches/R0b_to_R3.full.patch"

T=$(mktemp -d /tmp/r3gnu.XXXXXX)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/fwd" "$T/rev"
cp -a "$R0B/files/." "$T/fwd/"
cp -a "$R3/files/." "$T/rev/"

echo "[wsl-gnu] patch --version: $(patch --version | head -1)"
echo "[wsl-gnu] forward: cd fwd && patch -p1 --batch < R0b_to_R3.full.patch"
( cd "$T/fwd" && patch -p1 --batch < "$FULL" ) > "$T/fwd.log" 2>&1
echo "[wsl-gnu] forward rc=$? files=$(find "$T/fwd" -type f | wc -l) (期望 227)"

echo "[wsl-gnu] reverse: cd rev && patch -R -p1 --batch < R0b_to_R3.full.patch"
( cd "$T/rev" && patch -R -p1 --batch < "$FULL" ) > "$T/rev.log" 2>&1
echo "[wsl-gnu] reverse rc=$? files=$(find "$T/rev" -type f | wc -l) (期望 226)"

fwd_ok=0
fwd_bad=0
while IFS=$'\t' read -r rel bytes mt sha; do
  [ "$rel" = "relpath" ] && continue
  if cmp -s "$T/fwd/$rel" "$R3/files/$rel"; then
    fwd_ok=$((fwd_ok + 1))
  else
    echo "[wsl-gnu] FWD_BAD $rel"
    fwd_bad=$((fwd_bad + 1))
  fi
done < "$R3/FILELIST.tsv"

rev_ok=0
rev_bad=0
while IFS=$'\t' read -r rel bytes mt sha; do
  [ "$rel" = "relpath" ] && continue
  if cmp -s "$T/rev/$rel" "$R0B/files/$rel"; then
    rev_ok=$((rev_ok + 1))
  else
    echo "[wsl-gnu] REV_BAD $rel"
    rev_bad=$((rev_bad + 1))
  fi
done < "$R0B/FILELIST.tsv"

echo "[wsl-gnu] RESULT forward_ok=$fwd_ok/227 forward_bad=$fwd_bad reverse_ok=$rev_ok/226 reverse_bad=$rev_bad"
if [ "$fwd_ok" -ne 227 ] || [ "$fwd_bad" -ne 0 ] || [ "$rev_ok" -ne 226 ] || [ "$rev_bad" -ne 0 ]; then
  echo "[wsl-gnu] FAIL"
  sed -n '1,40p' "$T/fwd.log"
  sed -n '1,40p' "$T/rev.log"
  exit 1
fi
echo "[wsl-gnu] PASS（GNU patch 正向 227/227、反向 226/226 逐字节一致）"
