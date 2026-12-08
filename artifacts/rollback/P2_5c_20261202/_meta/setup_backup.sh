#!/usr/bin/env bash
#
# P2-5c（49c §6.5/§6.6）：回滚点建立 + 改前证据采集。
# 用法（仓库根目录）：bash artifacts/rollback/P2_5c_20261202/_meta/setup_backup.sh
#
# 备份面（5 个既有文件；P2-5c 只改脚本/基线，不碰 src/**）：
#   scripts/readability/code_shape_check.py   （--naming 加入点）
#   scripts/readability/code_shape_check.sh   （用法注释更新点）
#   scripts/readability/code_shape_baseline.json
#   scripts/linux/ci.sh                        （静态门禁阶段接线）
#   scripts/linux/format_baseline.txt          （只冻结，不改）
# 新增文件（回滚时删除）：scripts/readability/c1_static_gate.py/.sh、
#   scripts/readability/naming_baseline.json。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
B="$ROOT/artifacts/rollback/P2_5c_20261202"
EV="$B/_meta/evidence"

FILES=(
  scripts/readability/code_shape_check.py
  scripts/readability/code_shape_check.sh
  scripts/readability/code_shape_baseline.json
  scripts/linux/ci.sh
  scripts/linux/format_baseline.txt
)

mkdir -p "$EV/diffs" "$EV/before"
for f in "${FILES[@]}"; do
  mkdir -p "$B/files/$(dirname "$f")"
  cp -p "$f" "$B/files/$f" || { echo "copy failed: $f" >&2; exit 1; }
done

# 1) 回滚点完整性清单（用数组收 find 结果，避免 pipe-while 里子命令吃 stdin）
cd "$B" || exit 1
mapfile -t ALL_FILES < <(find files -type f | sort)
: >SHA256SUMS
: >FILELIST.tsv
for f in "${ALL_FILES[@]}"; do
  sha256sum "$f" >>SHA256SUMS
  printf '%s\t%s\t%s\n' "$f" "$(wc -c <"$f" | tr -d ' ')" "$(sha256sum "$f" | awk '{print $1}')" >>FILELIST.tsv
done
cd "$ROOT" || exit 1

# 2) 改前文件指纹/行数
{
  echo "== P2-5c backup: $(date '+%Y-%m-%d %H:%M:%S %z') =="
  echo "== root: $ROOT =="
  sha256sum "${FILES[@]}"
  echo
  wc -l "${FILES[@]}"
  echo
  echo "== scripts/readability 目录 =="
  ls -la scripts/readability
  echo
  echo "== git 状态：$(git rev-parse --is-inside-work-tree 2>/dev/null || echo 'no git repo') =="
} | tee "$EV/00_before_files.txt" >/dev/null

# 3) 改前门禁状态（shape / naming 不存在 / C1 不存在）
set +e
python3 scripts/readability/code_shape_check.py --check >"$EV/00_before_code_shape_check.log" 2>&1
echo "[before] code_shape_check.py --check rc=$?" | tee -a "$EV/00_before_code_shape_check.log"
python3 scripts/readability/code_shape_check.py --self-test >"$EV/00_before_code_shape_selftest.log" 2>&1
echo "[before] code_shape_check.py --self-test rc=$?" | tee -a "$EV/00_before_code_shape_selftest.log"
bash scripts/readability/code_shape_check.sh --report >"$EV/00_before_code_shape_report.log" 2>&1
echo "[before] code_shape_check.sh --report rc=$?" | tee -a "$EV/00_before_code_shape_report.log"
python3 scripts/lint_docs.py >"$EV/00_before_lint_docs.log" 2>&1
echo "[before] lint_docs rc=$?" | tee -a "$EV/00_before_lint_docs.log"
set -e

# 4) 基线计数（format / code_shape）
{
  echo "== format_baseline 计数（before） =="
  awk '!/^#/ && NF>=3 {n++; if ($1=="clean") c++; else if ($1=="debt") d++; else o++} END {printf "entries=%d clean=%d debt=%d other=%d\n", n, c, d, o}' \
    scripts/linux/format_baseline.txt
  echo
  echo "== code_shape_baseline 摘要（before） =="
  python3 - <<'PY'
import json
d = json.load(open("scripts/readability/code_shape_baseline.json", encoding="utf-8"))
print(json.dumps({"files": len(d.get("files", {})), "summary": d.get("summary")}, ensure_ascii=False))
PY
} | tee "$EV/00_before_baseline_counts.txt"

# 5) 现有 C1 / 命名规则侦察（结论：无 C1 门禁、无命名门禁）
{
  echo "== scripts/ 内 crash_point.h 引用（改前） =="
  grep -rn "crash_point\.h" scripts/ 2>/dev/null || echo "(none)"
  echo
  echo "== scripts/ 内是否有 C1 门禁字样 =="
  grep -rn "C1" scripts/ --include="*.sh" --include="*.py" 2>/dev/null || echo "(none)"
  echo
  echo "== src/** include test/support/crash_point.h（改前，grep 原始） =="
  grep -rn '#[[:space:]]*include.*crash_point\.h' src/ 2>/dev/null || echo "(0 处)"
  echo
  echo "== src/** 引用 crash_point 测试符号（改前，grep 原始；注释也算） =="
  grep -rnE '\b(CrashPointId|CrashAction|ParseCrashPoint|ParseCrashAction|CrashPointName|CrashActionName|CrashPointCategory|AllCrashPoints|kCrashPointEnv|kCrashActionEnv|kCrashTagEnv|kCrashExitCode|kCrashConfigErrorExitCode|crash_point[[:space:]]*::)\b' src/ 2>/dev/null || echo "(0 处)"
  echo
  echo "== 现有命名门禁脚本 =="
  ls -la scripts/readability/ | grep -i "naming" || echo "(无 naming 脚本)"
  echo
  echo "== .clang-tidy 命名规则 =="
  grep -n "identifier-naming" .clang-tidy
} | tee "$EV/00_before_c1_naming_recon.txt"

# 6) ci.sh 静态门禁阶段 / TARGETS 计数（before）
{
  echo "== ci.sh TARGETS 计数 =="
  python3 - <<'PY'
import re
text = open("scripts/linux/ci.sh", encoding="utf-8", errors="replace").read()
m = re.search(r"^TARGETS=\((.*?)\)$", text, re.M)
print("TARGETS=%d" % len(m.group(1).split()))
PY
  echo
  echo "== ci.sh 静态门禁 stage 行 =="
  grep -n "step \"" scripts/linux/ci.sh
} | tee "$EV/00_before_ci_stages.txt"

echo
echo "[setup_backup] done. 回滚点：$B"
ls -la "$B/_meta/evidence"
