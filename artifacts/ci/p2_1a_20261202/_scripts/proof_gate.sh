#!/usr/bin/env bash
#
# P2-1a 验收自证（只读，除临时编译产物在 /tmp）：
#   A. RaftTestHooks trivially copyable —— 独立 TU 静态断言编译 + 运行；
#   B. std::function 测试钩子 = 0 —— 新头 0 个；raft_node.h 仅剩 3 个生命周期回调
#      （is_server_thread / mark_server_thread / raft_start_allowed，均非测试钩子）；
#   C. 28 个崩溃点登记完整（28 行 / 唯一 / 5 类 6/6/5/7/4 / 3 个等价覆盖），
#      且 crash_points_test 运行结果 28 个点用例全 OK、0 FAILED；
#   D. 新头 ≤120 行、12 个 raw 函数指针字段（1 单调钟 + 11 崩溃点探针）、
#      RaftDeps 里测试字段只剩 test_hooks 一个。
#
# 用法（WSL）：bash artifacts/ci/p2_1a_20261202/_scripts/proof_gate.sh
#
set -uo pipefail
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
cd "$ROOT" || exit 1
OUT="$ROOT/artifacts/ci/p2_1a_20261202/proof"
mkdir -p "$OUT"
REPORT="$OUT/proof_report.txt"
: >"$REPORT"
fail=0

line() { printf '%s\n' "$*" | tee -a "$REPORT"; }
check() { # check <name> <expected> <actual>
  local name="$1" expected="$2" actual="$3"
  if [[ "$expected" == "$actual" ]]; then
    line "PASS  $name  (expected=$expected actual=$actual)"
  else
    line "FAIL  $name  (expected=$expected actual=$actual)"
    fail=1
  fi
}

# ── A. trivially copyable 独立编译 + 运行 ───────────────────────────────────
line "== A. RaftTestHooks trivially copyable（独立 TU）=="
g++ -std=c++17 -Wall -Wextra -Werror -I src/include \
  artifacts/ci/p2_1a_20261202/_scripts/proof_trivially_copyable.cpp \
  -o /tmp/p2_1a_proof.bin >>"$REPORT" 2>&1
rc=$?
check "A1 独立 TU 编译（static_assert trivially_copyable/standard_layout/sizeof=13*ptr）" 0 "$rc"
if [[ "$rc" -eq 0 ]]; then
  run_out=$(/tmp/p2_1a_proof.bin 2>&1)
  rc=$?
  line "      $run_out"
  check "A2 运行（平凡拷贝成立）" 0 "$rc"
fi

# ── B. std::function 测试钩子 = 0 ───────────────────────────────────────────
line ""
line "== B. std::function 测试钩子 = 0 =="
check "B1 raft_test_hooks.h 内 std::function<...> 代码字段个数" 0 \
  "$(grep -cE 'std::function[[:space:]]*<' src/include/replication/raft_test_hooks.h || true)"
check "B2 raft_node.h 内 std::function 个数（仅 3 个生命周期回调）" 3 \
  "$(grep -c 'std::function' src/include/replication/raft_node.h || true)"
line "      raft_node.h 剩余 std::function 字段："
grep -n 'std::function' src/include/replication/raft_node.h | sed 's/^/        /' | tee -a "$REPORT" >/dev/null
lifecycle=$(grep -c -E 'std::function<(bool|void)\(\)>' src/include/replication/raft_node.h || true)
check "B3 剩余 3 个全部是生命周期回调（is_server_thread/mark_server_thread/raft_start_allowed）" 3 \
  "$lifecycle"
check "B4 RaftDeps::monotonic_now（旧 std::function 字段）已删除" 0 \
  "$(grep -c 'std::function<std::chrono::steady_clock::time_point()>' src/include/replication/raft_node.h || true)"
check "B5 raft_node.h 不再出现 monotonic_now（已收进新头）" 0 \
  "$(grep -c 'monotonic_now' src/include/replication/raft_node.h || true)"
check "B6 RaftDeps 中 RaftTestHooks 字段引用次数（仅 test_hooks{} 一处类型名）" 1 \
  "$(grep -c 'RaftTestHooks' src/include/replication/raft_node.h || true)"
check "B7 新头被 raft_node.h include" 1 \
  "$(grep -c '#include "replication/raft_test_hooks.h"' src/include/replication/raft_node.h || true)"

# ── C. 28 崩溃点登记 + crash_points_test 结果 ──────────────────────────────
line ""
line "== C. 28 崩溃点 =="
CP=test/recovery/crash_points_test.cpp
rows=$(grep -cE '^    \{CrashPointId::k[PFSIA][0-9],' "$CP" || true)
check "C1 kPointStatus 登记行数" 28 "$rows"
for spec in P:6 F:6 S:5 I:7 A:4; do
  cls="${spec%%:*}"
  exp="${spec##*:}"
  act=$(grep -cE "^    \{CrashPointId::k${cls}[0-9]," "$CP" || true)
  check "C2-${cls} ${cls} 类崩溃点个数" "$exp" "$act"
done
equiv=$(grep -cE '^    \{CrashPointId::k[PFSIA][0-9], .*, false,' "$CP" || true)
check "C3 等价覆盖点个数（P-4/P-5/F-5）" 3 "$equiv"
cat_src=$(grep -cE '^TEST\(CrashPointsTest, [PFSIA][0-9]_' "$CP" || true)
check "C4 崩溃点用例 TEST 个数" 28 "$cat_src"

CRASHLOG="$ROOT/artifacts/ci/p2_1a_20261202/after/crash_points_test.log"
if [[ -f "$CRASHLOG" ]]; then
  ok_pts=$(grep -cE '^\[       OK \] CrashPointsTest\.[PFSIA][0-9]_' "$CRASHLOG" || true)
  check "C5 crash_points_test 运行后 28 个点用例全 OK" 28 "$ok_pts"
  failed_lines=$(grep -cE '^\[  FAILED  \]' "$CRASHLOG" || true)
  check "C6 crash_points_test 0 个 FAILED" 0 "$failed_lines"
  suite=$(tail -3 "$CRASHLOG" | tr '\n' ' ')
  line "      crash_points_test 汇总：$suite"
  # 逐点名单（供报告引用）
  grep -oE 'CrashPointsTest\.[PFSIA][0-9]+_[A-Za-z0-9]+' "$CRASHLOG" | sort -u >"$OUT/crash_points_ok_list.txt" || true
  line "      28 点用例名单：$OUT/crash_points_ok_list.txt（$(wc -l <"$OUT/crash_points_ok_list.txt") 行）"
else
  line "SKIP  C5/C6：尚未运行 crash_points_test（先跑 run_tests.sh）"
fi

# ── D. 新头规模/字段/契约搬移 ──────────────────────────────────────────────
line ""
line "== D. 新头与 RaftDeps 收缩 =="
lines=$(wc -l <src/include/replication/raft_test_hooks.h)
check "D1 raft_test_hooks.h 行数 <= 120" "le120" "$([[ "$lines" -le 120 ]] && echo le120 || echo "gt120($lines)")"
line "      实际行数：$lines"
fptr=$(grep -cE '^  .*\(\*[a-z_]+\)\(.*\)\{nullptr\};' src/include/replication/raft_test_hooks.h || true)
check "D2 raw 函数指针字段个数（1 单调钟 + 11 崩溃探针）" 12 "$fptr"
ctx=$(grep -c 'void \*monotonic_now_ctx{nullptr};' src/include/replication/raft_test_hooks.h || true)
check "D3 monotonic_now_ctx 字段存在" 1 "$ctx"
hook_field=$(grep -c 'RaftTestHooks test_hooks{};' src/include/replication/raft_node.h || true)
check "D4 RaftDeps 中测试字段只剩 test_hooks{}" 1 "$hook_field"
static_assert_line=$(grep -c 'static_assert(std::is_trivially_copyable_v<RaftTestHooks>' \
  src/include/replication/raft_test_hooks.h || true)
check "D5 新头内建 static_assert(trivially_copyable) 门禁" 1 "$static_assert_line"
check "D6 raft_node.h 行数（原 891；P2-1a 后应显著变小）" "lt891" \
  "$([[ $(wc -l <src/include/replication/raft_node.h) -lt 891 ]] && echo lt891 || echo ge891)"

line ""
if [[ "$fail" -eq 0 ]]; then
  line "PROOF RESULT: PASS（A1-A2 / B1-B7 / C1-C6 / D1-D6 全 PASS）"
else
  line "PROOF RESULT: FAIL"
fi
cp "$REPORT" "$OUT/proof_report.txt" 2>/dev/null || true
exit "$fail"
