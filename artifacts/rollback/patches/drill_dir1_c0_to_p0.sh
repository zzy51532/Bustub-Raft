#!/usr/bin/env bash
# P0-4 回滚演练（Linux/WSL 口径，GNU patch/diff/sha256sum）。
#
# 演练目标（对应 docs/整合/37 §2 P0-4）：
#   1. 临时目录复制 C0 基线（66 文件）→ `patch -p1` 正向应用；
#   2. 逐文件 sha256 与当前工作区一致（66/66）；
#   3. 反向可应用（`patch -R -p1`）且往返后仍与 C0 / 当前一致；
#   4. 在"已打 patch 的树"上跑 `scripts/linux/verify_dir1.sh --static-only`。
#
# 已知限制（会打印在日志里，不隐瞒）：
#   - C0 基线只覆盖 66 个关键文件，**没有全仓库 C0 快照**；因此静态门禁的临时树里，
#     patch 作用域外的文件（42 个 P0 新增文件、docs、artifacts 基线、CMakeLists 等）
#     复制自当前工作区。本演练证明的是"C0 内容 + patch = 当前内容"与"该树静态门禁 PASS"，
#     不等价于"C0 全仓库 + patch 可构建 / 可跑 18 阶段 CI"。
#   - 本机 Windows Git Bash 的 patch/diff 是 winuxcmd 移植版，故演练统一在 WSL Ubuntu 用 GNU 工具执行。
#
# 只写 /tmp（演练树）与调用方重定向的日志；不写仓库源码/build。
#
# 用法：
#   wsl -d Ubuntu -- bash -lc 'cd /mnt/c/.../bustub-master && bash artifacts/rollback/patches/drill_dir1_c0_to_p0.sh'
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/../../.." && pwd)"
C0="$REPO/artifacts/rollback/dir1_c0_20261128"
AFTER="$REPO/artifacts/rollback/p0_after_20261129"
PATCH="$SCRIPT_DIR/dir1_c0_to_p0.patch"
WORK="$(mktemp -d /tmp/p0_rollback_drill.XXXXXX)"
PASS=0
FAIL=0
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

ok()   { PASS=$((PASS + 1)); echo "[drill] PASS  $*"; }
bad()  { FAIL=$((FAIL + 1)); echo "[drill] FAIL  $*"; }
need() { [[ -f "$1" ]] || { echo "[drill] FATAL: 缺少 $1" >&2; exit 2; }; }

need "$C0/FILELIST.tsv"; need "$C0/SHA256SUMS"; need "$AFTER/SHA256SUMS"; need "$PATCH"

echo "== P0-4 回滚演练：C0 -> patch -p1 -> 对账 -> verify_dir1.sh --static-only =="
echo "date        = $(date '+%Y-%m-%d %H:%M:%S %z')"
echo "repo        = $REPO"
echo "c0          = $C0"
echo "after       = $AFTER"
echo "patch       = $PATCH"
echo "patch_sha256= $(sha256sum "$PATCH" | awk '{print $1}')"
echo "kernel      = $(uname -sr)"
echo "patch       = $(patch --version | head -1)"
echo "diff        = $(diff --version | head -1)"
echo "sha256sum   = $(sha256sum --version | head -1)"
echo "python3     = $(python3 --version)"
echo "workdir     = $WORK"
echo

# ── 0. 准备路径与校验清单 ──────────────────────────────────────────────────
awk -F'\t' 'NR>1 && $1!="" {sub(/^files\//,"",$1); print $1}' "$C0/FILELIST.tsv" > "$WORK/c0_paths.txt"
mapfile -t PATHS < "$WORK/c0_paths.txt"
[[ "${#PATHS[@]}" -eq 66 ]] || { echo "[drill] FATAL: C0 文件数 ${#PATHS[@]} != 66" >&2; exit 2; }

# C0 期望哈希（tree-relative）
sed 's#^\([0-9a-f]\{64\}\)  files/#\1  #' "$C0/SHA256SUMS" > "$WORK/c0.sums"
# 当前期望哈希（仅 patch 作用域 66 个文件）；来源=after 基线 SHA256SUMS
: > "$WORK/current.sums"
while IFS= read -r rel; do
  grep -F "  files/$rel" "$AFTER/SHA256SUMS" | sed 's#  files/#  #' >> "$WORK/current.sums"
done < "$WORK/c0_paths.txt"
[[ "$(wc -l < "$WORK/c0.sums")" -eq 66 ]] || bad "C0 期望清单行数 != 66"
[[ "$(wc -l < "$WORK/current.sums")" -eq 66 ]] || bad "当前期望清单行数 != 66"

# ── 1. 复制 C0 基线到临时树 + 前态对账 ─────────────────────────────────────
echo "---- 1) 临时目录复制 C0 基线 ----"
mkdir -p "$WORK/tree1"
cp -a "$C0/files/." "$WORK/tree1/"
N=$(find "$WORK/tree1" -type f | wc -l)
[[ "$N" -eq 66 ]] && ok "tree1 文件数 = 66（$WORK/tree1）" || bad "tree1 文件数 = $N != 66"
if (cd "$WORK/tree1" && sha256sum -c "$WORK/c0.sums" > "$WORK/tree1.prepatch.sha.log" 2>&1); then
  ok "前态对账：tree1 逐文件 sha256 == C0 基线（66/66）"
else
  bad "前态对账失败，见 $WORK/tree1.prepatch.sha.log"; sed -n '1,20p' "$WORK/tree1.prepatch.sha.log"
fi

# ── 2. 正向 patch -p1 --dry-run + 真应用 ────────────────────────────────────
echo
echo "---- 2) patch -p1 正向应用（先 --dry-run） ----"
echo "\$ cd tree1 && patch -p1 --dry-run < dir1_c0_to_p0.patch"
if (cd "$WORK/tree1" && patch -p1 --dry-run < "$PATCH" > "$WORK/tree1.dryrun.log" 2>&1); then
  ok "正向 --dry-run 干净（0 reject）"
else
  bad "正向 --dry-run 失败"; sed -n '1,40p' "$WORK/tree1.dryrun.log"
fi
echo "\$ cd tree1 && patch -p1 < dir1_c0_to_p0.patch"
START=$(date +%s)
if (cd "$WORK/tree1" && patch -p1 < "$PATCH" > "$WORK/tree1.apply.log" 2>&1); then
  ok "正向应用成功：$(grep -c '^patching file' "$WORK/tree1.apply.log") 个文件 patching，耗时 $(( $(date +%s) - START ))s"
else
  bad "正向应用失败"; sed -n '1,40p' "$WORK/tree1.apply.log"
fi
echo "   （patch 输出末尾：）"; tail -3 "$WORK/tree1.apply.log" | sed 's/^/   /'

echo
echo "---- 3) 逐文件 sha256 与当前工作区对账（patch 作用域 66 文件） ----"
if (cd "$WORK/tree1" && sha256sum -c "$WORK/current.sums" > "$WORK/tree1.postpatch.sha.log" 2>&1); then
  ok "后态对账：tree1 逐文件 sha256 == 当前工作区（66/66 OK）"
else
  bad "后态对账失败（$(grep -c ': FAILED' "$WORK/tree1.postpatch.sha.log" || true) 个 FAILED）"
  sed -n '1,20p' "$WORK/tree1.postpatch.sha.log"
fi
awk '{print $2}' "$WORK/tree1.postpatch.sha.log" >/dev/null 2>&1 || true

# ── 4. 反向应用往返（patch -R） ─────────────────────────────────────────────
echo
echo "---- 4) 反向可应用性（patch -R -p1）与往返一致性 ----"
echo "\$ cd tree1 && patch -R -p1 --dry-run < dir1_c0_to_p0.patch"
if (cd "$WORK/tree1" && patch -R -p1 --dry-run < "$PATCH" > "$WORK/tree1.reverse.dryrun.log" 2>&1); then
  ok "反向 --dry-run 干净"
else
  bad "反向 --dry-run 失败"; sed -n '1,40p' "$WORK/tree1.reverse.dryrun.log"
fi
if (cd "$WORK/tree1" && patch -R -p1 < "$PATCH" > "$WORK/tree1.reverse.log" 2>&1); then
  if (cd "$WORK/tree1" && sha256sum -c "$WORK/c0.sums" > "$WORK/tree1.reverse.sha.log" 2>&1); then
    ok "反向应用后逐文件 sha256 == C0 基线（66/66）"
  else
    bad "反向应用后与 C0 不一致"; sed -n '1,20p' "$WORK/tree1.reverse.sha.log"
  fi
else
  bad "反向应用失败"; sed -n '1,40p' "$WORK/tree1.reverse.log"
fi
if (cd "$WORK/tree1" && patch -p1 < "$PATCH" > "$WORK/tree1.reapply.log" 2>&1) \
   && (cd "$WORK/tree1" && sha256sum -c "$WORK/current.sums" > "$WORK/tree1.reapply.sha.log" 2>&1); then
  ok "再次正向应用后仍 == 当前工作区（往返 2 次一致）"
else
  bad "往返复应用失败"; sed -n '1,20p' "$WORK/tree1.reapply.sha.log" 2>/dev/null
fi

# ── 5. 静态门禁：在"已打 patch 的树"上跑 verify_dir1.sh --static-only ──────
echo
echo "---- 5) verify_dir1.sh --static-only（临时树） ----"
TREE2="$WORK/tree2"
mkdir -p "$TREE2"
cp -a "$REPO/src" "$REPO/test" "$REPO/scripts" "$REPO/tools" "$TREE2"/
mkdir -p "$TREE2/docs" "$TREE2/artifacts/ci/p5_s1_baseline" "$TREE2/artifacts/ci/t16_s6" \
         "$TREE2/artifacts/p0_1_p0_3" "$TREE2/artifacts/p0_2_timeline"
cp -a "$REPO/docs/整合" "$TREE2/docs/"
cp -a "$REPO/artifacts/ci/p5_s1_baseline/disk_format.sha256" \
      "$REPO/artifacts/ci/p5_s1_baseline/wire_constants.txt" "$TREE2/artifacts/ci/p5_s1_baseline/"
cp -a "$REPO/artifacts/ci/t16_s6/public_api_61.txt" "$TREE2/artifacts/ci/t16_s6/"
cp -a "$REPO/artifacts/p0_1_p0_3/REPORT.md" "$TREE2/artifacts/p0_1_p0_3/"
cp -a "$REPO/artifacts/p0_2_timeline/README.md" "$TREE2/artifacts/p0_2_timeline/"
# 注意：tree2 先复制当前工作区（提供 patch 作用域外的文件），再用 C0 基线覆盖 66 个
# patch 作用域文件 —— 等价于"在 C0 内容上打 patch"，同时让静态门禁能看到其余文件。
cp -a "$C0/files/." "$TREE2/"
if (cd "$TREE2" && sha256sum -c "$WORK/c0.sums" > "$WORK/tree2.prepatch.sha.log" 2>&1); then
  ok "tree2 前态：66 个 patch 作用域文件 == C0 基线"
else
  bad "tree2 前态不一致"; sed -n '1,20p' "$WORK/tree2.prepatch.sha.log"
fi
echo "\$ cd tree2 && patch -p1 < dir1_c0_to_p0.patch"
if (cd "$TREE2" && patch -p1 < "$PATCH" > "$WORK/tree2.apply.log" 2>&1); then
  ok "tree2 正向应用成功"
else
  bad "tree2 正向应用失败"; sed -n '1,40p' "$WORK/tree2.apply.log"
fi
if (cd "$TREE2" && sha256sum -c "$WORK/current.sums" > "$WORK/tree2.postpatch.sha.log" 2>&1); then
  ok "tree2 后态：66 个 patch 作用域文件 == 当前工作区"
else
  bad "tree2 后态不一致"; sed -n '1,20p' "$WORK/tree2.postpatch.sha.log"
fi
echo "\$ cd tree2 && bash scripts/linux/verify_dir1.sh --static-only"
if (cd "$TREE2" && bash scripts/linux/verify_dir1.sh --static-only > "$WORK/tree2.verify_dir1.log" 2>&1); then
  ok "verify_dir1.sh --static-only RESULT: PASS（$(grep -c '^\[dir1\] PASS' "$WORK/tree2.verify_dir1.log") 组 PASS）"
else
  bad "verify_dir1.sh --static-only FAIL"; sed -n '1,40p' "$WORK/tree2.verify_dir1.log"
fi
echo "   static gate 输出："
sed 's/^/   /' "$WORK/tree2.verify_dir1.log"

# ── 6. 摘要 ─────────────────────────────────────────────────────────────────
echo
echo "== 摘要 =="
echo "PASS=${PASS} FAIL=${FAIL}"
echo "限制：C0 基线只覆盖 66 文件（无全仓库 C0 快照）；tree2 中 patch 作用域外文件复制自当前"
echo "      工作区，因此本演练证明 patch 正确性与静态门禁 PASS，**不**声称 C0 全仓库可构建。"
[[ "$FAIL" -eq 0 ]] && echo "RESULT: PASS" || echo "RESULT: FAIL"
[[ "$FAIL" -eq 0 ]] || exit 1
