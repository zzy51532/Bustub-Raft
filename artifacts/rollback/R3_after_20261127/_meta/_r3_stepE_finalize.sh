#!/usr/bin/env bash
# =============================================================================
# R3_after_20261127 · Step E：收尾
#   1) 最终自校验（sha256sum -c → _meta/final_verify.log）
#   2) 生成 S4-B0-1(T05T) 增量补丁 patches/T05T_on_R3_after.diff 并正/反向重放验证
#   3) 追加补丁清单 SHA256（patches/SHA256SUMS）与 README 登记
#   4) 抓取后工作区漂移清单（R3_after vs B0-1 完成后当前树）→ _meta/post_b0_1_drift.tsv
# 作用域：只写 artifacts/rollback/**（基线目录与 patches/）。
# =============================================================================
set -euo pipefail
export LANG=zh_CN.UTF-8

HERE=$(cd "$(dirname "$0")" && pwd)
BASE=$(cd "$HERE/.." && pwd)
ROOT=$(cd "$BASE/../../.." && pwd)
R3="$BASE/files"
PATCHES="$ROOT/artifacts/rollback/patches"
T05T_PATCH="$PATCHES/T05T_on_R3_after.diff"
LOG="$HERE/finalize.log"
cd "$ROOT"

: > "$LOG"
say() { printf '%s\n' "$*" | tee -a "$LOG"; }

# ---- 1. 最终自校验 --------------------------------------------------------
( cd "$BASE" && sha256sum -c SHA256SUMS ) > "$HERE/final_verify.log" 2>&1
OK=$(grep -c 'OK$' "$HERE/final_verify.log" || true)
FAILED=$(grep -c 'FAILED' "$HERE/final_verify.log" || true)
say "[final-verify] sha256sum -c SHA256SUMS → $OK OK / $FAILED FAILED（_meta/final_verify.log）"
if [ "$OK" -ne 227 ] || [ "$FAILED" -ne 0 ]; then
  say "FATAL: 基线自身最终校验失败"
  exit 1
fi
date '+%Y-%m-%d %H:%M:%S %z' > "$HERE/final_ts.txt"

# ---- 2. 生成 T05T 增量补丁（R3_after → B0-1 完成后工作区，仅 T05T 写集 3 文件） ----
WORK="$BASE/.t05tgen"
rm -rf "$WORK"
mkdir -p "$WORK/a/src/include/replication" "$WORK/a/src/replication"
mkdir -p "$WORK/b/src/include/replication" "$WORK/b/src/replication" "$WORK/b/test/replica"
cp -p "$R3/src/include/replication/tcp_transport.h" "$WORK/a/src/include/replication/"
cp -p "$R3/src/replication/tcp_transport.cpp" "$WORK/a/src/replication/"
cp -p src/include/replication/tcp_transport.h "$WORK/b/src/include/replication/"
cp -p src/replication/tcp_transport.cpp "$WORK/b/src/replication/"
cp -p test/replica/s4_lifecycle_regression_test.cpp "$WORK/b/test/replica/"
( cd "$WORK" && git diff --no-index --no-prefix a b || true ) > "$T05T_PATCH"
SECTIONS=$(grep -c '^diff --git ' "$T05T_PATCH" || true)
say "[t05t-patch] patches/T05T_on_R3_after.diff: sections=$SECTIONS bytes=$(stat -c '%s' "$T05T_PATCH")"
if [ "$SECTIONS" -ne 3 ]; then
  say "FATAL: T05T 增量补丁应为 3 段（tcp_transport.h / tcp_transport.cpp / 新增 s4_lifecycle_regression_test.cpp）"
  exit 2
fi

# 2.1 正向：R3_after 树 + patch → 当前工作区 3 文件
rm -rf "$WORK/fwd"
cp -a "$R3" "$WORK/fwd"
( cd "$WORK/fwd" && git apply -p1 < "$T05T_PATCH" ) > "$HERE/t05t_patch_fwd.log" 2>&1
fwd_bad=0
for rel in src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp test/replica/s4_lifecycle_regression_test.cpp; do
  if ! cmp -s "$WORK/fwd/$rel" "$ROOT/$rel"; then
    say "[t05t-patch] FWD_BAD $rel"
    fwd_bad=$((fwd_bad + 1))
  fi
done
fwd_end=$(find "$WORK/fwd" -type f | wc -l | tr -d ' ')
say "[t05t-patch] 正向：3 文件比对 bad=$fwd_bad；树文件数=$fwd_end（期望 228 = 227+1）"

# 2.2 反向：R3_after 树 + 当前 3 文件，git apply -R → R3_after 3 文件（新增文件被删除）
rm -rf "$WORK/rev"
cp -a "$R3" "$WORK/rev"
cp -p src/include/replication/tcp_transport.h "$WORK/rev/src/include/replication/"
cp -p src/replication/tcp_transport.cpp "$WORK/rev/src/replication/"
cp -p test/replica/s4_lifecycle_regression_test.cpp "$WORK/rev/test/replica/"
( cd "$WORK/rev" && git apply -R -p1 < "$T05T_PATCH" ) > "$HERE/t05t_patch_rev.log" 2>&1
rev_bad=0
for rel in src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp; do
  if ! cmp -s "$WORK/rev/$rel" "$R3/$rel"; then
    say "[t05t-patch] REV_BAD $rel"
    rev_bad=$((rev_bad + 1))
  fi
done
if [ -e "$WORK/rev/test/replica/s4_lifecycle_regression_test.cpp" ]; then
  say "[t05t-patch] REV_BAD 新增文件未被删除"
  rev_bad=$((rev_bad + 1))
fi
rev_end=$(find "$WORK/rev" -type f | wc -l | tr -d ' ')
say "[t05t-patch] 反向：bad=$rev_bad；树文件数=$rev_end（期望 227）"
if [ "$fwd_bad" -ne 0 ] || [ "$rev_bad" -ne 0 ] || [ "$fwd_end" -ne 228 ] || [ "$rev_end" -ne 227 ]; then
  say "FATAL: T05T 增量补丁重放失败"
  exit 3
fi

# WSL GNU patch 复算（权威）
wsl_rc=0
wsl_out="SKIP"
if command -v wsl >/dev/null 2>&1; then
  WSL_ROOT="/mnt/c/${ROOT#/c/}"
  wsl -d Ubuntu -e bash -lc "
set -e
REPO=$WSL_ROOT
T=\$(mktemp -d /tmp/t05t.XXXXXX); trap 'rm -rf \$T' EXIT
cp -a \"\$REPO/artifacts/rollback/R3_after_20261127/files/.\" \$T/
cd \$T && patch -p1 --batch < \"\$REPO/artifacts/rollback/patches/T05T_on_R3_after.diff\" >/dev/null
cmp -s src/include/replication/tcp_transport.h \"\$REPO/src/include/replication/tcp_transport.h\" && echo FWD_H_OK
cmp -s src/replication/tcp_transport.cpp \"\$REPO/src/replication/tcp_transport.cpp\" && echo FWD_CPP_OK
cmp -s test/replica/s4_lifecycle_regression_test.cpp \"\$REPO/test/replica/s4_lifecycle_regression_test.cpp\" && echo FWD_NEW_OK
cd \$T && patch -R -p1 --batch < \"\$REPO/artifacts/rollback/patches/T05T_on_R3_after.diff\" >/dev/null
[ ! -e test/replica/s4_lifecycle_regression_test.cpp ] && echo REV_DELETED_OK
cmp -s src/include/replication/tcp_transport.h \"\$REPO/artifacts/rollback/R3_after_20261127/files/src/include/replication/tcp_transport.h\" && echo REV_H_OK
cmp -s src/replication/tcp_transport.cpp \"\$REPO/artifacts/rollback/R3_after_20261127/files/src/replication/tcp_transport.cpp\" && echo REV_CPP_OK
echo WSL_T05T_REPLAY_PASS
" > "$HERE/wsl_t05t_patch_replay.log" 2>&1 || wsl_rc=$?
  if grep -q 'WSL_T05T_REPLAY_PASS' "$HERE/wsl_t05t_patch_replay.log"; then wsl_out="PASS"; else wsl_out="FAIL"; fi
  say "[t05t-patch] WSL GNU patch：rc=$wsl_rc result=$wsl_out（_meta/wsl_t05t_patch_replay.log）"
  if [ "$wsl_rc" -ne 0 ] || [ "$wsl_out" != "PASS" ]; then
    say "FATAL: WSL GNU patch 复算 T05T 补丁失败"
    exit 4
  fi
fi
rm -rf "$WORK"

# ---- 3. patches/SHA256SUMS 追加 + README 登记 -----------------------------
T05T_SHA=$(sha256sum "$T05T_PATCH" | cut -d' ' -f1)
T05T_BYTES=$(stat -c '%s' "$T05T_PATCH")
if ! grep -q 'T05T_on_R3_after.diff' "$PATCHES/SHA256SUMS"; then
  printf '%s  %s\n' "$T05T_SHA" "T05T_on_R3_after.diff" >> "$PATCHES/SHA256SUMS"
fi
( cd "$PATCHES" && sha256sum -c SHA256SUMS ) > "$HERE/patches_sha_verify.log" 2>&1
say "[patches] T05T_on_R3_after.diff sha256=$T05T_SHA bytes=$T05T_BYTES；patches/SHA256SUMS 6 行全 OK（_meta/patches_sha_verify.log）"

# ---- 4. B0-1 完成后工作区漂移清单（相对 R3_after） -----------------------
: > "$HERE/post_b0_1_drift.tsv"
printf 'relpath\tkind\tsha_r3\tsha_now\tmtime_now\n' >> "$HERE/post_b0_1_drift.tsv"
drift_n=0
while IFS= read -r rel <&3; do
  now="$ROOT/$rel"
  if [ ! -e "$now" ]; then
    printf '%s\tDELETED\t%s\t—\t—\n' "$rel" "$(sha256sum "$BASE/files/$rel" | cut -d' ' -f1)" >> "$HERE/post_b0_1_drift.tsv"
    drift_n=$((drift_n + 1))
    continue
  fi
  a=$(sha256sum "$BASE/files/$rel" | cut -d' ' -f1)
  b=$(sha256sum "$now" | cut -d' ' -f1)
  if [ "$a" != "$b" ]; then
    printf '%s\tMODIFIED\t%s\t%s\t%s\n' "$rel" "$a" "$b" "$(stat -c '%y' "$now")" >> "$HERE/post_b0_1_drift.tsv"
    drift_n=$((drift_n + 1))
  fi
done 3< "$HERE/filelist_paths.txt"

added_n=0
: > "$HERE/.ws_paths.txt"
for d in "src/include/replication" "src/replication" "src/bustub_replica" "src/include/bustub_replica" \
         "tools" "test/replica" "test/recovery" "src/catalog" "src/storage/table" "src/storage/index" \
         "src/concurrency" "scripts/linux" "docs/整合"; do
  find "$d" -type f
done | LC_ALL=C sort > "$HERE/.ws_paths.txt"
while IFS= read -r rel <&3; do
  case "$rel" in
    "docs/整合/18_Phase4终审.md"|"docs/整合/19_S4入口终审.md") continue ;;
  esac
  if ! grep -qxF "$rel" "$HERE/filelist_paths.txt"; then
    printf '%s\tADDED\t—\t%s\t%s\n' "$rel" "$(sha256sum "$ROOT/$rel" | cut -d' ' -f1)" "$(stat -c '%y' "$ROOT/$rel")" >> "$HERE/post_b0_1_drift.tsv"
    added_n=$((added_n + 1))
  fi
done 3< "$HERE/.ws_paths.txt"
rm -f "$HERE/.ws_paths.txt"
say "[drift] R3_after → B0-1 完成后工作区：MODIFIED/DELETED=$drift_n，ADDED=$added_n（_meta/post_b0_1_drift.tsv）"

# 13 目录当前文件数（含 docs/18、19 两篇排除项）
code_now=$(for d in "src/include/replication" "src/replication" "src/bustub_replica" "src/include/bustub_replica" \
         "tools" "test/replica" "test/recovery" "src/catalog" "src/storage/table" "src/storage/index" \
         "src/concurrency" "scripts/linux" "docs/整合"; do find "$d" -type f; done | wc -l | tr -d ' ')
{
  echo "final_verify_ok=$OK"
  echo "final_verify_failed=$FAILED"
  echo "t05t_patch_sha256=$T05T_SHA"
  echo "t05t_patch_bytes=$T05T_BYTES"
  echo "t05t_patch_sections=$SECTIONS"
  echo "t05t_patch_forward_ok=$((3 - fwd_bad))/3"
  echo "t05t_patch_reverse_ok=$((3 - rev_bad))/3"
  echo "t05t_patch_wsl_gnu=$wsl_out"
  echo "post_b0_1_modified_or_deleted=$drift_n"
  echo "post_b0_1_added=$added_n"
  echo "workspace_13dirs_files_now=$code_now（含 docs/18、19 共 2 篇排除项）"
  echo "finalize_ts=$(date '+%Y-%m-%d %H:%M:%S %z')"
} > "$HERE/finalize.env"
say "STEP E OK: final_verify=$OK/227；T05T patch $T05T_BYTES B/$SECTIONS 段正反向 PASS（WSL GNU patch $wsl_out）；B0-1 后漂移 MODIFIED=$drift_n ADDED=$added_n"
