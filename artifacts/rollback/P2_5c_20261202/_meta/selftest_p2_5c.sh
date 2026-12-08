#!/usr/bin/env bash
#
# P2-5c 自测：① 当前仓库 PASS；② /tmp（系统临时目录）违规样例能红；③ --update-baseline 只减不增。
# 用法（仓库根目录）：bash artifacts/rollback/P2_5c_20261202/_meta/selftest_p2_5c.sh
# 证据写入 artifacts/rollback/P2_5c_20261202/_meta/evidence/selftest/。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
B="$ROOT/artifacts/rollback/P2_5c_20261202"
EV="$B/_meta/evidence/selftest"
mkdir -p "$EV"

PY=()
if command -v python3 >/dev/null 2>&1; then PY=(python3); elif command -v python >/dev/null 2>&1; then PY=(python); else PY=(py -3); fi
export PYTHONIOENCODING=utf-8 PYTHONUTF8=1
TMP_BASE="$(mktemp -d 2>/dev/null || mktemp -d -t p2_5c)"
trap 'rm -rf "$TMP_BASE"' EXIT

rc_all=0

echo "== 1) 当前仓库 PASS（shape / naming / C1 / self-test）==" | tee "$EV/01_repo_pass.log"

set +e
bash scripts/readability/code_shape_check.sh --check >>"$EV/01_repo_pass.log" 2>&1
rc_shape=$?
bash scripts/readability/naming_check.sh --check >>"$EV/01_repo_pass.log" 2>&1
rc_naming=$?
bash scripts/readability/c1_static_gate.sh >>"$EV/01_repo_pass.log" 2>&1
rc_c1=$?
"${PY[@]}" scripts/readability/naming_check.py --self-test >>"$EV/01_repo_pass.log" 2>&1
rc_naming_st=$?
"${PY[@]}" scripts/readability/c1_static_gate.py --self-test >>"$EV/01_repo_pass.log" 2>&1
rc_c1_st=$?
bash scripts/readability/code_shape_check.sh --self-test >>"$EV/01_repo_pass.log" 2>&1
rc_shape_st=$?
set -e
{
  echo "[selftest] repo: code_shape rc=$rc_shape naming rc=$rc_naming c1 rc=$rc_c1 naming-self rc=$rc_naming_st c1-self rc=$rc_c1_st shape-self rc=$rc_shape_st"
} | tee -a "$EV/01_repo_pass.log"
if [ "$rc_shape" -ne 0 ] || [ "$rc_naming" -ne 0 ] || [ "$rc_c1" -ne 0 ] ||
   [ "$rc_naming_st" -ne 0 ] || [ "$rc_c1_st" -ne 0 ] || [ "$rc_shape_st" -ne 0 ]; then
  rc_all=1
fi

# ---------------------------------------------------------------- 2) 命名违规样例能红
echo | tee -a "$EV/01_repo_pass.log"
echo "== 2) /tmp 命名违规样例（应红）==" | tee "$EV/02_tmp_naming_red.log"
N="$TMP_BASE/naming_fixture"
mkdir -p "$N/src/replication"
cat >"$N/src/replication/bad_case.cpp" <<'EOF'
// P2-5c 违规样例：类型小写 / 常量无 k / 函数 camelCase / 变量 camelCase
struct replica_probe_result {
  int count;
};

inline constexpr int MAX_RETRIES = 3;
static const auto max_attempts = 5;

auto doWork(int maxCount) -> int {
  int sentinelValue = maxCount;
  return sentinelValue;
}
EOF
cat >"$N/src/replication/BadFileName.cpp" <<'EOF'
int ok() { return 0; }
EOF
set +e
"${PY[@]}" scripts/readability/naming_check.py --root "$N" --check >>"$EV/02_tmp_naming_red.log" 2>&1
rc_naming_red=$?
set -e
{
  echo "[selftest] naming fixture rc=$rc_naming_red（期望 1）"
  echo "== 命中 kind 汇总 =="
  python3 - "$EV/02_tmp_naming_red.log" <<'PY'
import re, sys
text = open(sys.argv[1], encoding="utf-8", errors="replace").read()
kinds = re.findall(r"FAIL [^\n]*?: (type_name|constant|enum_value|function_name|variable|parameter|namespace|file_name):", text)
from collections import Counter
print(Counter(kinds))
PY
} | tee -a "$EV/02_tmp_naming_red.log"
if [ "$rc_naming_red" -ne 1 ]; then rc_all=1; fi
for kind in type_name constant function_name variable file_name; do
  if grep -q ": $kind:" "$EV/02_tmp_naming_red.log"; then
    echo "[selftest] naming kind $kind -> 红 OK" | tee -a "$EV/02_tmp_naming_red.log"
  else
    echo "[selftest] naming kind $kind -> 未命中（FAIL）" | tee -a "$EV/02_tmp_naming_red.log"
    rc_all=1
  fi
done

# 正向对照：同样的样例但命名全部合规 -> 应绿
N_OK="$TMP_BASE/naming_ok"
mkdir -p "$N_OK/src/replication"
cat >"$N_OK/src/replication/good_case.cpp" <<'EOF'
struct ReplicaProbeResult {
  int count;
};
inline constexpr int kMaxRetries = 3;
auto DoWork(int max_count) -> int {
  int sentinel_value = max_count;
  return sentinel_value;
}
EOF
set +e
"${PY[@]}" scripts/readability/naming_check.py --root "$N_OK" --check >>"$EV/02_tmp_naming_red.log" 2>&1
rc_naming_ok=$?
set -e
echo "[selftest] naming 合规样例 rc=$rc_naming_ok（期望 0）" | tee -a "$EV/02_tmp_naming_red.log"
if [ "$rc_naming_ok" -ne 0 ]; then rc_all=1; fi

# ---------------------------------------------------------------- 3) C1 违规样例能红
echo | tee -a "$EV/01_repo_pass.log"
echo "== 3) /tmp C1 违规样例（应红）==" | tee "$EV/03_tmp_c1_red.log"
C="$TMP_BASE/c1_fixture"
mkdir -p "$C/src/replication"
cat >"$C/src/replication/bad_include.cpp" <<'EOF'
// P2-5c C1 违规样例：生产代码 include 测试崩溃点头
#include "test/support/crash_point.h"
int main() { return 0; }
EOF
cat >"$C/src/replication/bad_symbol.cpp" <<'EOF'
void Probe() {
  crash_point::Hit(CrashPointId::kP1);
}
EOF
set +e
"${PY[@]}" scripts/readability/c1_static_gate.py --root "$C" >>"$EV/03_tmp_c1_red.log" 2>&1
rc_c1_red=$?
set -e
echo "[selftest] c1 fixture rc=$rc_c1_red（期望 1）" | tee -a "$EV/03_tmp_c1_red.log"
if [ "$rc_c1_red" -ne 1 ]; then rc_all=1; fi
for kind in c1_include c1_symbol; do
  if grep -q ": $kind:" "$EV/03_tmp_c1_red.log"; then
    echo "[selftest] c1 kind $kind -> 红 OK" | tee -a "$EV/03_tmp_c1_red.log"
  else
    echo "[selftest] c1 kind $kind -> 未命中（FAIL）" | tee -a "$EV/03_tmp_c1_red.log"
    rc_all=1
  fi
done

# ---------------------------------------------------------------- 4) --update-baseline 只减不增
echo | tee -a "$EV/01_repo_pass.log"
echo "== 4) --update-baseline 只减不增（加一条 allow 应被拒绝，rc=2）==" | tee "$EV/04_baseline_tighten.log"
cp -p scripts/readability/naming_baseline.json "$TMP_BASE/naming_baseline.before.json"
restore_baseline() { cp -p "$TMP_BASE/naming_baseline.before.json" scripts/readability/naming_baseline.json; }
trap 'rm -rf "$TMP_BASE"' EXIT
# 模拟"基线登记得比现状少"（删掉一条已有 allow）；--update-baseline 若照写就会新增债 -> 必须拒绝。
"${PY[@]}" - <<'PY' | tee -a "$EV/04_baseline_tighten.log"
import json
p = "scripts/readability/naming_baseline.json"
data = json.load(open(p, encoding="utf-8"))
files = data["files"]
entry = files.get("test/support/crash_point.cpp")
removed = entry["allow"].pop() if entry and entry.get("allow") else None
json.dump(data, open(p, "w", encoding="utf-8"), ensure_ascii=False, indent=2, sort_keys=True)
print("[selftest] 已临时从基线删除 1 条 allow（模拟少登记债务）：", removed)
PY
set +e
"${PY[@]}" scripts/readability/naming_check.py --update-baseline >>"$EV/04_baseline_tighten.log" 2>&1
rc_tighten=$?
set -e
restore_baseline
sha_restored="$(sha256sum scripts/readability/naming_baseline.json | awk '{print $1}')"
sha_expected="$(sha256sum "$TMP_BASE/naming_baseline.before.json" | awk '{print $1}')"
{
  echo "[selftest] --update-baseline rc=$rc_tighten（期望 2 = 拒绝加债）"
  echo "[selftest] 基线已还原：sha256=$sha_restored（与改前一致=$([ "$sha_restored" = "$sha_expected" ] && echo yes || echo no)）"
} | tee -a "$EV/04_baseline_tighten.log"
if [ "$rc_tighten" -ne 2 ] || [ "$sha_restored" != "$sha_expected" ]; then rc_all=1; fi

# ---------------------------------------------------------------- 5) 收尾
{
  echo
  echo "== 自测结论：$([ "$rc_all" -eq 0 ] && echo 'ALL PASS' || echo 'FAILED')（rc_all=$rc_all）=="
  echo "临时夹具目录：$TMP_BASE（已删除）"
} | tee "$EV/00_summary.log"
exit "$rc_all"
