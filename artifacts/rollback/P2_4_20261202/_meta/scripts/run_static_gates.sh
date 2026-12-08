#!/usr/bin/env bash
# P2-4：独立静态门禁证据 + 默认构建 target/用例计数。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)"
cd "$ROOT" || exit 1
EVID="$ROOT/artifacts/rollback/P2_4_20261202/_meta/evidence"
mkdir -p "$EVID"

echo "[gates] == verify_dir1.sh --static-only =="
if bash scripts/linux/verify_dir1.sh --static-only >"$EVID/p2_4_verify_dir1_static.log" 2>&1; then
  grep -c "PASS" "$EVID/p2_4_verify_dir1_static.log" | sed 's/^/[gates] dir1 PASS lines: /'
  tail -1 "$EVID/p2_4_verify_dir1_static.log" | sed 's/^/  /'
else
  echo "[gates] FAILED dir1" >&2; tail -30 "$EVID/p2_4_verify_dir1_static.log" >&2; exit 1
fi

echo "[gates] == verify_phase6.sh --static-only =="
if bash scripts/linux/verify_phase6.sh --static-only >"$EVID/p2_4_verify_phase6_static.log" 2>&1; then
  grep -c "\[p6\] PASS" "$EVID/p2_4_verify_phase6_static.log" | sed 's/^/[gates] p6 PASS lines: /'
  tail -1 "$EVID/p2_4_verify_phase6_static.log" | sed 's/^/  /'
else
  echo "[gates] FAILED phase6" >&2; tail -30 "$EVID/p2_4_verify_phase6_static.log" >&2; exit 1
fi

echo "[gates] == format_check（默认 scope）=="
bash scripts/linux/format_check.sh >"$EVID/p2_4_format_gate.log" 2>&1 || { echo "[gates] FAILED format" >&2; exit 1; }
tail -1 "$EVID/p2_4_format_gate.log" | sed 's/^/  /'

echo "[gates] == code_shape_check --check =="
bash scripts/readability/code_shape_check.sh --check >"$EVID/p2_4_code_shape_gate.log" 2>&1 || { echo "[gates] FAILED shape" >&2; exit 1; }
grep "ok：" "$EVID/p2_4_code_shape_gate.log" | tail -1 | sed 's/^/  /'

echo "[gates] == 默认 OFF 构建：58 个 TARGETS 的用例计数 =="
# 从 ci.sh 读取 TARGETS（不经 source，避免执行脚本）
mapfile -t TARGETS < <(sed -n '/^TARGETS=(/s/^TARGETS=(//p' scripts/linux/ci.sh | sed 's/)$//' | tr ' ' '\n' | grep -v '^$')
total=0
missing=0
: >"$EVID/p2_4_default_target_cases.tsv"
for t in "${TARGETS[@]}"; do
  bin="build-linux/test/$t"
  if [ ! -x "$bin" ]; then
    echo -e "$t\tMISSING" >>"$EVID/p2_4_default_target_cases.tsv"
    missing=$((missing + 1))
    continue
  fi
  cases=$("$bin" --gtest_list_tests 2>/dev/null | grep -cE '^  ')
  echo -e "$t\t$cases" >>"$EVID/p2_4_default_target_cases.tsv"
  total=$((total + cases))
done
echo "[gates] 默认 TARGETS=$((${#TARGETS[@]} - missing)) 个可执行 / ${#TARGETS[@]} 个登记；用例数=${total}；missing=${missing}"
echo "[gates] RESULT: PASS"
