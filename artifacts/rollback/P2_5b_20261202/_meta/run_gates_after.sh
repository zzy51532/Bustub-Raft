#!/usr/bin/env bash
# P2-5b：格式化 + 基线更新后的全部门禁复跑（format / dir1 / phase6 / docs / layers / shape）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
B="$ROOT/artifacts/rollback/P2_5b_20261202"
EV="$B/_meta/evidence"
mkdir -p "$EV"

echo "== baseline 计数（after） =="
awk '!/^#/ && NF>=3 {n++; if ($1=="clean") c++; else if ($1=="debt") d++} END {printf "entries=%d clean=%d debt=%d\n", n, c, d}' \
  scripts/linux/format_baseline.txt | tee "$EV/baseline_counts_after.txt"
echo "== baseline diff（before vs after，应只有 10 行） =="
diff -u "$B/_meta/format_baseline.before.txt" scripts/linux/format_baseline.txt > "$EV/baseline_10lines.diff"
echo "diff 行数: $(grep -c '^[-+][^-+]' "$EV/baseline_10lines.diff")（预期 20 = 10 删 + 10 增）"
echo "== disk_format diff（应只有 2 哈希 + 4 说明） =="
diff -u "$B/_meta/disk_format.sha256.before" artifacts/ci/p5_s1_baseline/disk_format.sha256 > "$EV/disk_format.diff"
cat "$EV/disk_format.diff"

run_gate() {
  local name="$1" log="$2"; shift 2
  set +e
  "$@" > "$EV/$log" 2>&1
  local rc=$?
  set -e
  printf '[gate] %-22s rc=%s  %s\n' "$name" "$rc" "$log"
  return "$rc"
}

echo
echo "== 门禁复跑 =="
FAILED=0

run_gate "format full" "format_check_full_after.log" bash scripts/linux/format_check.sh || FAILED=1
tail -2 "$EV/format_check_full_after.log" | sed 's/^/    /'

run_gate "dir1 static" "verify_dir1_static_after.log" bash scripts/linux/verify_dir1.sh --static-only || FAILED=1
tail -2 "$EV/verify_dir1_static_after.log" | sed 's/^/    /'

run_gate "phase6 static" "verify_phase6_static_after.log" bash scripts/linux/verify_phase6.sh --static-only || FAILED=1
tail -2 "$EV/verify_phase6_static_after.log" | sed 's/^/    /'

run_gate "lint_docs.py" "lint_docs_after.log" python3 scripts/lint_docs.py || FAILED=1
tail -2 "$EV/lint_docs_after.log" | sed 's/^/    /'

run_gate "lint_docs.sh" "lint_docs_sh_after.log" bash scripts/linux/lint_docs.sh || FAILED=1
tail -2 "$EV/lint_docs_sh_after.log" | sed 's/^/    /'

run_gate "layers" "layers_after.log" bash scripts/linux/check_layers.sh || FAILED=1
tail -2 "$EV/layers_after.log" | sed 's/^/    /'

run_gate "code_shape" "code_shape_after_final.log" bash scripts/readability/code_shape_check.sh --check || FAILED=1
tail -3 "$EV/code_shape_after_final.log" | sed 's/^/    /'

echo
echo "[run_gates_after] FAILED=$FAILED"
exit "$FAILED"
