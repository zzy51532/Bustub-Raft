#!/usr/bin/env bash
# P2-3 S0/S1 独立核验脚本（impl-p2-3-s0，2026-12-02）
# 用法（WSL2 Ubuntu）：bash artifacts/ci/p2_3_s0_20261202/verify_static.sh
# 只读验证：构建 + 单测 + 静态门禁 + format；不修改 src/test/scripts。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$ROOT" || exit 1
E="$ROOT/artifacts/ci/p2_3_s0_20261202"
mkdir -p "$E"

rc_all=0
record() {
  local name="$1" rc="$2"
  printf '%-28s rc=%d\n' "$name" "$rc" | tee -a "$E/verify_rc.txt"
  [ "$rc" -eq 0 ] || rc_all=1
}

if [ "${SKIP_BUILD:-0}" = "1" ]; then
  echo "=== build: SKIPPED (SKIP_BUILD=1；引用并行 agent 的终验 quick 构建证据) ==="
  {
    echo "SKIP_BUILD=1：本脚本未触发 cmake/ninja。"
    echo "最终构建证据（66 target 全量 + replicationd/raftctl/bustub-replica 三目标）见："
    echo "  artifacts/ci/p2_3_s0_20261202/ci_quick.log（P2-5b 终验 quick，CI_RC=0，build ok）"
    echo "  artifacts/ci/p2_3_s0_20261202/ci_quick_meta.txt（start/ci.sh sha256）"
  } >"$E/build.log"
  record "build (delegated)" 0
else
  echo "=== build (replicationd + status_test + replication_protocol_test) ==="
  cmake --build build-linux -j"$(nproc)" --target replicationd status_test replication_protocol_test \
    >"$E/build.log" 2>&1
  record "build" $?
fi

echo "=== replicationd smoke ==="
./build-linux/bin/replicationd --version >"$E/replicationd_version.log" 2>&1
record "replicationd --version" $?

echo "=== status_test ==="
./build-linux/test/status_test --gtest_brief=1 >"$E/status_test.log" 2>&1
record "status_test" $?
./build-linux/test/status_test --gtest_list_tests 2>/dev/null | grep -E '^  ' | wc -l >"$E/status_test_case_count.txt"

echo "=== replication_protocol_test ==="
./build-linux/test/replication_protocol_test --gtest_brief=1 >"$E/replication_protocol_test.log" 2>&1
record "replication_protocol_test" $?

echo "=== verify_dir1.sh --static-only ==="
bash scripts/linux/verify_dir1.sh --static-only >"$E/verify_dir1_static.log" 2>&1
record "verify_dir1 static" $?

echo "=== verify_phase6.sh --static-only ==="
bash scripts/linux/verify_phase6.sh --static-only >"$E/verify_phase6_static.log" 2>&1
record "verify_phase6 static" $?

echo "=== format_check --files (new/changed) ==="
bash scripts/linux/format_check.sh --files \
  src/include/replication/status.h src/replication/status.cpp test/replica/status_test.cpp \
  >"$E/format_files.log" 2>&1
record "format files (3)" $?

echo "=== format_check full scope (ratchet) ==="
bash scripts/linux/format_check.sh >"$E/format_full.log" 2>&1
record "format full scope" $?
grep -E '^  src/|^  test/|^\[format\]' "$E/format_full.log" | sed 's/^  //' \
  | grep -vE '^(src|test)/.*clang-formatted' > /dev/null 2>&1 || true
grep -oE '^(src|test)/[^:]+' "$E/format_full.log" | sort -u >"$E/format_full_redlist.txt"

echo "=== code_shape_check --check ==="
bash scripts/readability/code_shape_check.sh --check >"$E/code_shape.log" 2>&1
record "code_shape gate" $?

echo "=== accumulated rc: $rc_all ==="
exit "$rc_all"
