#!/usr/bin/env bash
#
# 一键 CI：构建 → 单测 → ASan → TSan → UBSan → Valgrind → 覆盖率 → 压测
#
# 用法：
#   scripts/linux/ci.sh              # 全量（几分钟；含 Valgrind 与覆盖率）
#   scripts/linux/ci.sh --quick      # 提交前快速自检（构建 + 单测 + 压测，约 1 分钟）
#   scripts/linux/ci.sh --no-valgrind --no-coverage
#
# 退出码：0 = 全绿；1 = 有阶段失败（失败阶段会打印出来）。
#
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1

QUICK=0
RUN_VALGRIND=1
RUN_COVERAGE=1
for arg in "$@"; do
  case "$arg" in
    --quick) QUICK=1; RUN_VALGRIND=0; RUN_COVERAGE=0 ;;
    --no-valgrind) RUN_VALGRIND=0 ;;
    --no-coverage) RUN_COVERAGE=0 ;;
    -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

TARGETS=(log_replication_test tcp_robustness_test replication_concurrency_test replication_protocol_test wal_file_test durability_test idempotency_test election_test snapshot_test snapshot_state_test chunked_snapshot_test partition_test log_store_test compaction_test symmetric_raft_test metrics_test startup_test fault_injection_test file_util_test wal_record_test log_test auth_test multi_node_test crash_matrix_test append_batch_test prevote_test fault_rpc_test linearizability_test cluster_faults_test dst_test wal_log_test sql_command_test sql_state_machine_test raft_state_test raft_node_test raft_p0_regression_test transport_port_test sql_replica_service_test)
FAILED=0
declare -a SUMMARY=()

record() { SUMMARY+=("$(printf '%-22s %s' "$1" "$2")"); }
step() { printf '\n== %s ==\n' "$1"; }

build_targets() {
  local dir="$1"
  cmake --build "$dir" -j"$(nproc)" --target "${TARGETS[@]}" >"/tmp/ci_build_${dir//\//_}.log" 2>&1
}

run_tests() {
  local dir="$1" prefix="$2"
  local rc=0
  for target in "${TARGETS[@]}"; do
    if ! "./$dir/test/$target" --gtest_brief=1 >"/tmp/ci_${prefix}_${target}.log" 2>&1; then
      echo "  FAILED: $dir/test/$target (see /tmp/ci_${prefix}_${target}.log)"
      rc=1
    fi
  done
  return "$rc"
}

# ---------------------------------------------------------------- 1. 常规构建
step "build (RelWithDebInfo)"
if build_targets build-linux; then
  record "build" "ok"
else
  record "build" "FAILED"
  tail -30 /tmp/ci_build_build-linux.log
  exit 1
fi

# ---------------------------------------------------------------- 2. 单测
step "unit tests"
if run_tests build-linux base; then record "unit tests" "ok"; else record "unit tests" "FAILED"; FAILED=1; fi

# ---------------------------------------------------------------- 2.5 分层检查（core 不依赖 test harness）
step "layer check"
if bash "$ROOT/scripts/linux/check_layers.sh"; then
  record "layer check" "ok"
else
  record "layer check" "FAILED"
  FAILED=1
fi

# ---------------------------------------------------------------- 2.6 文档检查（T5）
step "docs check"
if bash "$ROOT/scripts/linux/lint_docs.sh"; then
  record "docs check" "ok"
else
  record "docs check" "FAILED"
  FAILED=1
fi

# ---------------------------------------------------------------- 2.7 格式化检查（C12）
step "format check"
if bash "$ROOT/scripts/linux/format_check.sh"; then
  record "format check" "ok"
else
  record "format check" "FAILED"
  FAILED=1
fi

# ---------------------------------------------------------------- 2.8 在线备份验证（目标 B 短周期项）
step "online backup"
if BUILD_DIR="$ROOT/build-linux" bash "$ROOT/scripts/linux/verify_backup.sh" >/tmp/ci_backup.log 2>&1; then
  record "online backup" "ok"
else
  record "online backup" "FAILED"
  FAILED=1
  tail -40 /tmp/ci_backup.log
fi

# ---------------------------------------------------------------- 3. 压测
if [ "$QUICK" -eq 0 ]; then
  step "p4 deployment drills"
  if BUILD_DIR="$ROOT/build-linux" bash "$ROOT/scripts/linux/verify_p4.sh" 23000 >/tmp/ci_p4.log 2>&1; then
    record "p4 drills" "ok"
  else
    record "p4 drills" "FAILED"
    FAILED=1
    tail -30 /tmp/ci_p4.log
  fi
fi

if [ "$QUICK" -eq 0 ]; then
  step "p5 fault injection + soak"
  if BUILD_DIR="$ROOT/build-linux" SOAK_SECONDS=20 bash "$ROOT/scripts/linux/verify_p5.sh" 24200 >/tmp/ci_p5.log 2>&1; then
    record "p5 drills" "ok"
  else
    record "p5 drills" "FAILED"
    FAILED=1
    tail -40 /tmp/ci_p5.log
  fi
fi

step "stress (repeat + shuffle)"
stress_rc=0
./build-linux/test/tcp_robustness_test --gtest_repeat=10 --gtest_shuffle --gtest_brief=1 >/tmp/ci_stress.log 2>&1 || stress_rc=1
./build-linux/test/replication_protocol_test --gtest_repeat=10 --gtest_shuffle --gtest_brief=1 >>/tmp/ci_stress.log 2>&1 || stress_rc=1
if [ "$stress_rc" -eq 0 ]; then record "stress x10" "ok"; else record "stress x10" "FAILED"; FAILED=1; fi

if [ "$QUICK" -eq 0 ]; then
  # -------------------------------------------------------------- 4. ASan
  step "ASan (Debug)"
  asan_rc=0
  # 用 RelWithDebInfo + 显式 -fsanitize=address，而不是 Debug：
  # 本仓 Debug 会给课上代码加 -Werror，而课上代码本身有 -Wreorder 之类的问题，
  # 那些跟我们要测的复制模块无关，不该让 ASan 阶段替它们背锅。
  cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUSTUB_SANITIZER= \
    -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g -O1" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address" >/dev/null 2>&1 || asan_rc=1
  build_targets build-asan || asan_rc=1
  for target in "${TARGETS[@]}"; do
    ASAN_OPTIONS=detect_leaks=1 "./build-asan/test/$target" --gtest_brief=1 >"/tmp/ci_asan_$target.log" 2>&1 || asan_rc=1
  done
  if grep -qE "ERROR: (Address|Leak)Sanitizer" /tmp/ci_asan_*.log 2>/dev/null; then asan_rc=1; fi
  if [ "$asan_rc" -eq 0 ]; then record "asan" "ok"; else record "asan" "FAILED"; FAILED=1; fi

  # -------------------------------------------------------------- 5. TSan
  step "TSan (data races)"
  tsan_rc=0
  cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" >/dev/null 2>&1 || tsan_rc=1
  build_targets build-tsan || tsan_rc=1
  for target in "${TARGETS[@]}"; do
    TSAN_OPTIONS="halt_on_error=0" "./build-tsan/test/$target" --gtest_brief=1 >"/tmp/ci_tsan_$target.log" 2>&1 || tsan_rc=1
  done
  if grep -q "WARNING: ThreadSanitizer" /tmp/ci_tsan_*.log 2>/dev/null; then tsan_rc=1; fi
  if [ "$tsan_rc" -eq 0 ]; then record "tsan" "ok (0 races)"; else record "tsan" "FAILED"; FAILED=1; fi

  # -------------------------------------------------------------- 6. UBSan
  step "UBSan (undefined behavior)"
  ubsan_rc=0
  cmake -S . -B build-ubsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUSTUB_SANITIZER= \
    -DCMAKE_CXX_FLAGS="-fsanitize=undefined -fno-sanitize-recover=all -g -O1" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=undefined" >/dev/null 2>&1 || ubsan_rc=1
  build_targets build-ubsan || ubsan_rc=1
  for target in "${TARGETS[@]}"; do
    "./build-ubsan/test/$target" --gtest_brief=1 >"/tmp/ci_ubsan_$target.log" 2>&1 || ubsan_rc=1
  done
  if grep -q "runtime error:" /tmp/ci_ubsan_*.log 2>/dev/null; then ubsan_rc=1; fi
  if [ "$ubsan_rc" -eq 0 ]; then record "ubsan" "ok"; else record "ubsan" "FAILED"; FAILED=1; fi

  # -------------------------------------------------------------- 7. Valgrind
  if [ "$RUN_VALGRIND" -eq 1 ]; then
    step "valgrind (memcheck)"
    vg_rc=0
    valgrind --error-exitcode=9 --leak-check=full --log-file=/tmp/ci_valgrind.log \
      ./build-linux/test/replication_protocol_test --gtest_brief=1 >/tmp/ci_valgrind_run.log 2>&1 || vg_rc=1
    if [ "$vg_rc" -eq 0 ]; then record "valgrind" "ok"; else record "valgrind" "FAILED"; FAILED=1; fi
  fi

  # -------------------------------------------------------------- 8. 覆盖率
  if [ "$RUN_COVERAGE" -eq 1 ]; then
    step "coverage (src/replication)"
    cov_rc=0
    cmake -S . -B build-cov -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUSTUB_SANITIZER= \
      -DCMAKE_CXX_FLAGS="--coverage -fprofile-update=atomic" -DCMAKE_EXE_LINKER_FLAGS="--coverage" >/dev/null 2>&1 || cov_rc=1
    build_targets build-cov || cov_rc=1
    ( cd build-cov && for target in "${TARGETS[@]}"; do "./test/$target" --gtest_brief=1 >/dev/null 2>&1; done ) || cov_rc=1
    IGN="inconsistent,corrupt,missing,unused,source,mismatch,negative,gcov,format,deprecated"
    lcov --capture --directory build-cov --output-file /tmp/ci_cov.info --rc branch_coverage=1 \
      --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1
    lcov --extract /tmp/ci_cov.info "$ROOT/src/replication/*" --output-file /tmp/ci_cov_repl.info \
      --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1
    summary=$(lcov --summary /tmp/ci_cov_repl.info --rc branch_coverage=1 --ignore-errors "$IGN" 2>&1 | grep -E "lines|functions" | tr '\n' ' ')
    if [ "$cov_rc" -eq 0 ]; then record "coverage" "$summary"; else record "coverage" "FAILED"; FAILED=1; fi
  fi
fi

# ---------------------------------------------------------------- 汇总
printf '\n===== CI summary =====\n'
for line in "${SUMMARY[@]}"; do printf '%s\n' "$line"; done
if [ "$FAILED" -ne 0 ]; then
  printf '\nRESULT: FAILED\n'
  exit 1
fi
printf '\nRESULT: PASS\n'
