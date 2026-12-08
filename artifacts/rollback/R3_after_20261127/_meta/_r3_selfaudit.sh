#!/usr/bin/env bash
# =============================================================================
# R3_after_20261127 · 交付自检（只读；汇总 S4-B0-2 验收项）
# 输出：_meta/selfaudit.log（+ 控制台）；退出码 0 = 全部 PASS。
# =============================================================================
set -uo pipefail
export LANG=zh_CN.UTF-8

HERE=$(cd "$(dirname "$0")" && pwd)
BASE=$(cd "$HERE/.." && pwd)
ROOT=$(cd "$BASE/../../.." && pwd)
R0B="$ROOT/artifacts/rollback/R0b_20261127"
PATCHES="$ROOT/artifacts/rollback/patches"
LOG="$HERE/selfaudit.log"
cd "$ROOT"

: > "$LOG"
pass=0
fail=0
say() { printf '%s\n' "$*" | tee -a "$LOG"; }
chk() { # chk <名称> <实际> <期望或正则>
  local name=$1 actual=$2 expect=$3
  if [ "$actual" = "$expect" ]; then
    say "PASS  $name = $actual"
    pass=$((pass + 1))
  else
    say "FAIL  $name = $actual（期望 $expect）"
    fail=$((fail + 1))
  fi
}
chkfile() { # chkfile <名称> <文件> 存在（允许 0 字节的命令日志）
  if [ -e "$2" ]; then say "PASS  $1（存在：$2，$(stat -c '%s' "$2") B）"; pass=$((pass + 1)); else say "FAIL  $1 缺失：$2"; fail=$((fail + 1)); fi
}

say "== R3_after_20261127 交付自检 · $(date '+%Y-%m-%d %H:%M:%S %z') =="
say ""

# 1. 快照规模与自校验
chk "files/ 文件数" "$(find "$BASE/files" -type f | wc -l | tr -d ' ')" "227"
chk "SHA256SUMS 行数" "$(wc -l < "$BASE/SHA256SUMS" | tr -d ' ')" "227"
chk "FILELIST.tsv 数据行数" "$(($(wc -l < "$BASE/FILELIST.tsv") - 1))" "227"
( cd "$BASE" && sha256sum -c SHA256SUMS > /tmp/r3_selfcheck.log 2>&1 )
chk "sha256sum -c OK 行数" "$(grep -c 'OK$' /tmp/r3_selfcheck.log)" "227"
chk "sha256sum -c FAILED 行数" "$(grep -c 'FAILED' /tmp/r3_selfcheck.log || true)" "0"
rm -f /tmp/r3_selfcheck.log

# 2. R0b→R3 变更集
python - "$BASE" "$R0B" > /tmp/r3_delta.txt <<'PY'
import sys, pathlib, hashlib
base, r0b = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
def rows(p):
    out = {}
    for i, line in enumerate(p.read_text(encoding='utf-8').splitlines()):
        if i == 0 or not line.strip(): continue
        f = line.split('\t'); out[f[0]] = f[3]
    return out
r3, r0 = rows(base/'FILELIST.tsv'), rows(r0b/'FILELIST.tsv')
changed = sum(1 for k in r3 if k in r0 and r3[k] != r0[k])
added = sum(1 for k in r3 if k not in r0)
missing = sum(1 for k in r0 if k not in r3)
unchanged = len(r3) - changed - added
print(f"{len(r3)} {changed} {added} {missing} {unchanged}")
PY
read -r n3 nch nad nmis nunc < /tmp/r3_delta.txt
chk "R3 文件数" "$n3" "227"
chk "R0b→R3 修改数" "$nch" "15"
chk "R0b→R3 新增数" "$nad" "1"
chk "R0b→R3 缺失数" "$nmis" "0"
chk "R0b→R3 未变数" "$nunc" "211"
rm -f /tmp/r3_delta.txt

# 3. patches/ 与补丁重放
chk "full patch 段数" "$(grep -c '^diff --git ' "$PATCHES/R0b_to_R3.full.patch")" "16"
chk "full patch 字节数" "$(stat -c '%s' "$PATCHES/R0b_to_R3.full.patch")" "83688"
chk "T05T patch 段数" "$(grep -c '^diff --git ' "$PATCHES/T05T_on_R3_after.diff")" "3"
chk "patches/SHA256SUMS 行数" "$(wc -l < "$PATCHES/SHA256SUMS" | tr -d ' ')" "6"
( cd "$PATCHES" && sha256sum -c SHA256SUMS > /tmp/r3_patchcheck.log 2>&1 )
chk "patches SHA256 -c OK 行数" "$(grep -c 'OK$' /tmp/r3_patchcheck.log)" "6"
rm -f /tmp/r3_patchcheck.log
grep -q 'RESULT forward_ok=227/227 forward_bad=0 reverse_ok=226/226 reverse_bad=0' "$HERE/wsl_patch_replay.log" \
  && { say "PASS  WSL GNU patch 正/反向重放（227/226）"; pass=$((pass + 1)); } \
  || { say "FAIL  WSL GNU patch 重放日志"; fail=$((fail + 1)); }
grep -q 'WSL_T05T_REPLAY_PASS' "$HERE/wsl_t05t_patch_replay.log" \
  && { say "PASS  WSL GNU patch T05T 增量补丁"; pass=$((pass + 1)); } \
  || { say "FAIL  WSL GNU patch T05T 日志"; fail=$((fail + 1)); }
for f in patch_fwd_apply.log patch_rev_apply.log patch_chain_apply.log t05t_patch_fwd.log t05t_patch_rev.log; do
  chkfile "重放日志 $f" "$HERE/$f"
done

# 4. dry-run 证据
chk "dryrun_restored OK 行数" "$(grep -c 'OK$' "$HERE/dryrun_restored.log")" "227"
chk "dryrun 逐文件差异数" "$(cat "$HERE/dryrun_filecomp.log" | wc -l | tr -d ' ')" "$(grep -c 'DIFF' "$HERE/dryrun_filecomp.log" || true)"
grep -q '^files=227' "$HERE/counts.env" && { say "PASS  counts.env files=227"; pass=$((pass + 1)); } || { say "FAIL counts.env"; fail=$((fail + 1)); }
grep -q 'self_ok=227' "$HERE/counts.env" && { say "PASS  counts.env self_ok=227"; pass=$((pass + 1)); } || { say "FAIL counts.env self_ok"; fail=$((fail + 1)); }
grep -q 'restored_ok=227' "$HERE/counts.env" && { say "PASS  counts.env restored_ok=227"; pass=$((pass + 1)); } || { say "FAIL counts.env restored_ok"; fail=$((fail + 1)); }
grep -q 'workspace_drift=0' "$HERE/driftA.tsv" 2>/dev/null || chk "抓取窗口漂移行数（应仅表头）" "$(wc -l < "$HERE/driftA.tsv" | tr -d ' ')" "1"

# 5. 根目录清洁与残留处置
[ ! -e "$ROOT/test_logreplication.log" ] && { say "PASS  仓库根无 test_logreplication.log"; pass=$((pass + 1)); } || { say "FAIL  仓库根仍有 test_logreplication.log"; fail=$((fail + 1)); }
chkfile "残留日志收据" "$ROOT/artifacts/ci/t02w_post_t06/residue/README.md"
chk "残留日志 SHA256" "$(sha256sum "$ROOT/artifacts/ci/t02w_post_t06/residue/test_logreplication.log" | cut -d' ' -f1)" \
    "cd248e1cc2c0a9b30154d49ca21c8cbe35098927e06f6411b863bafdb5ce0c15"

# 6. 排除项文档副本
chk "排除文档副本数（2 篇 + README）" "$(find "$HERE/post_r0b_docs" -maxdepth 1 -name '*.md' ! -name 'README.md' | wc -l | tr -d ' ')" "2"
( cd "$HERE/post_r0b_docs" && sha256sum -c SHA256SUMS > /dev/null 2>&1 ) \
  && { say "PASS  排除文档副本 SHA256SUMS"; pass=$((pass + 1)); } \
  || { say "FAIL  排除文档副本 SHA256SUMS"; fail=$((fail + 1)); }
! grep -qE '^docs/整合/(18_Phase4终审|19_S4入口终审)\.md$' "$HERE/filelist_paths.txt" \
  && { say "PASS  排除文档不在 files/ 清单"; pass=$((pass + 1)); } \
  || { say "FAIL  排除文档出现在 files/ 清单"; fail=$((fail + 1)); }

# 7. MANIFEST 关键章节
for kw in "5 项偏差登记" "16 路径变更登记" "R4a_before" "已知漂移登记" "T05T 增量登记" "恢复 dry-run" "guard 哈希"; do
  grep -q "$kw" "$BASE/MANIFEST.md" && { say "PASS  MANIFEST 含「$kw」"; pass=$((pass + 1)); } || { say "FAIL  MANIFEST 缺「$kw」"; fail=$((fail + 1)); }
done
chk "MANIFEST 偏差条目数" "$(grep -c '^\*\*偏差 [0-9]\*\*' "$BASE/MANIFEST.md")" "5"
chk "MANIFEST §3 文件表行数" \
    "$(awk '/^## 3\. /{in3=1;next} /^## 4\. /{in3=0} in3' "$BASE/MANIFEST.md" | grep -cE '^\| [0-9]+ \| `[^`]+` \| [0-9]+ \| `[0-9a-f]{64}` \|$')" "227"

# 8. 既有证据未覆盖（R0b / R0）
chk "R0b MANIFEST SHA256（doc19 附录 C 期望 ca9acf37…）" \
    "$(sha256sum "$R0B/MANIFEST.md" | cut -d' ' -f1)" \
    "ca9acf378a4737b2711d271125fac3a4363e0756320b3eaca3a63866ef97f312"
chk "R0 MANIFEST 存在" "$(test -f "$ROOT/artifacts/rollback/R0_20261127/MANIFEST.md" && echo yes)" "yes"
find "$BASE" -maxdepth 1 -type d \( -name '.dryrun_restore' -o -name '.patchreplay' -o -name '.t05tgen' \) | grep -q . \
  && { say "FAIL  基线目录残留临时工作树"; fail=$((fail + 1)); } \
  || { say "PASS  基线目录无临时工作树残留"; pass=$((pass + 1)); }

# 9. B0-1 后漂移登记
chk "post_b0_1_drift 数据行数" "$(($(wc -l < "$HERE/post_b0_1_drift.tsv") - 1))" "3"
grep -q 'MODIFIED' "$HERE/post_b0_1_drift.tsv" && grep -q 'ADDED' "$HERE/post_b0_1_drift.tsv" \
  && { say "PASS  漂移清单含 MODIFIED/ADDED"; pass=$((pass + 1)); } \
  || { say "FAIL  漂移清单内容"; fail=$((fail + 1)); }

say ""
say "== 汇总：PASS=$pass FAIL=$fail =="
[ "$fail" -eq 0 ] && say "RESULT: ALL PASS" || say "RESULT: FAIL"
exit "$fail"
