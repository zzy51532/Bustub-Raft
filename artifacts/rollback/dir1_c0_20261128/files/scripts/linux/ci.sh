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

# Phase 5 S6：+5 个新增测试（config/builder/app/embedded/no_setter）+ 2 个既有缺口
# （log_recovery / s4_lifecycle）+ 1 个 3 节点 SQL e2e（replica_sql_e2e）。
# Phase 6 S6：+4 个新增测试（object_store / snapshot_archiver / wal_archive /
# replica_archive_service）+ P6 静态门禁 + PITR 本地 e2e，共 50 个 target。
# Phase 7 P4c：既有 50 个 target 全部保留，另把 P7 新增的 4 个 gtest 纳入 CI
# （archive_coordinator / wal_timeline / s3_internal / s3_sigv4），共 54 个 target；
# coverage 阶段同时统计 src/replication + src/bustub_replica，并加覆盖率门禁
# （src/replication 行 ≥83.7%，P6/P7 新增源文件行 ≥80%）。
TARGETS=(log_replication_test tcp_robustness_test replication_concurrency_test replication_protocol_test wal_file_test durability_test idempotency_test election_test snapshot_test snapshot_state_test chunked_snapshot_test partition_test log_store_test compaction_test symmetric_raft_test metrics_test startup_test fault_injection_test file_util_test wal_record_test log_test auth_test multi_node_test crash_matrix_test append_batch_test prevote_test fault_rpc_test linearizability_test cluster_faults_test dst_test wal_log_test sql_command_test sql_state_machine_test raft_state_test raft_node_test raft_p0_regression_test transport_port_test sql_replica_service_test replica_config_test replica_builder_test replica_app_test replica_embedded_test replica_no_setter_after_start_test replica_sql_e2e_test log_recovery_test s4_lifecycle_regression_test object_store_test snapshot_archiver_test wal_archive_test replica_archive_service_test archive_coordinator_test wal_timeline_test s3_internal_test s3_sigv4_test)
# P4c 覆盖率门禁口径（与 docs/整合/31_Phase7_P4c_coverage.md 对齐）：
#   - 总行覆盖：src/replication（历史 83.7% 基线口径，Phase 5 起沿用）；
#   - 新增文件：P6/P7 新增源码（不含 P3 的 S3 后端共享层：默认 OFF 构建下其中
#     真实后端专用行不可达，单独在 object_store/s3 测试里按编译开关验证）；
#   - src/bustub_replica 与合并口径只报告、不设门禁（不在历史基线内）。
COV_LINE_GATE=83.7
COV_NEW_FILE_GATE=80.0
NEW_FILES=(src/replication/object_store.cpp src/replication/local_object_store.cpp src/replication/s3_object_store.cpp src/replication/snapshot_archiver.cpp src/replication/wal_archive.cpp src/replication/wal_timeline.cpp src/bustub_replica/archive_coordinator.cpp src/bustub_replica/replica_archive_service.cpp)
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

# ---------------------------------------------------------------- 2.75 P6 静态门禁（Phase 6 S6；quick/full 都跑）
step "p6 static gate"
if bash "$ROOT/scripts/linux/verify_phase6.sh" --static-only >/tmp/ci_p6_static.log 2>&1; then
  record "p6 static gate" "ok"
else
  record "p6 static gate" "FAILED"
  FAILED=1
  tail -40 /tmp/ci_p6_static.log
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

# ---------------------------------------------------------------- 2.9 PITR 本地 e2e（Phase 6 S6；真实 WalLog 段 + 快照归档）
step "p6 pitr e2e"
pitr_rc=0
# pitr_test.py 需要 bin/replicationd + bin/raftctl（test target 构建不会产出它们）；
# P4c 起同时构建并运行 C++ PITR 内核自测（bustub-pitr-test，16 例错误路径/退出码契约）。
cmake --build "$ROOT/build-linux" -j"$(nproc)" --target replicationd raftctl bustub-pitr-test >/tmp/ci_pitr_build.log 2>&1 ||
  pitr_rc=1
if [[ "$pitr_rc" -eq 0 ]] &&
  "$ROOT/build-linux/bin/bustub-pitr-test" >/tmp/ci_pitr_unit.log 2>&1; then :; else
  pitr_rc=1
fi
if [[ "$pitr_rc" -eq 0 ]] &&
  python3 "$ROOT/scripts/linux/pitr_test.py" --build-dir "$ROOT/build-linux" >/tmp/ci_pitr.log 2>&1; then
  record "p6 pitr e2e" "ok"
else
  record "p6 pitr e2e" "FAILED"
  FAILED=1
  tail -40 /tmp/ci_pitr.log 2>/dev/null || tail -20 /tmp/ci_pitr_build.log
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
    step "coverage (src/replication + src/bustub_replica)"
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
    lcov --extract /tmp/ci_cov.info "$ROOT/src/bustub_replica/*" --output-file /tmp/ci_cov_replica.info \
      --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1
    lcov -a /tmp/ci_cov_repl.info -a /tmp/ci_cov_replica.info -o /tmp/ci_cov_combined.info \
      --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1
    new_extract_args=()
    for new_file in "${NEW_FILES[@]}"; do new_extract_args+=("$ROOT/$new_file"); done
    lcov --extract /tmp/ci_cov_combined.info "${new_extract_args[@]}" --output-file /tmp/ci_cov_new.info \
      --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1

    # 从 lcov info 直接累加 LF/LH（比解析 lcov --summary 的百分比更稳，门禁判定用整数比）。
    info_totals() {
      awk -F: '/^LF:/{lf+=$2} /^LH:/{lh+=$2} END{printf "%d %d", lh+0, lf+0}' "$1"
    }
    read -r repl_lh repl_lf < <(info_totals /tmp/ci_cov_repl.info)
    read -r new_lh new_lf < <(info_totals /tmp/ci_cov_new.info)
    read -r replica_lh replica_lf < <(info_totals /tmp/ci_cov_replica.info)
    read -r comb_lh comb_lf < <(info_totals /tmp/ci_cov_combined.info)
    cov_rates() {
      awk -v h="$1" -v l="$2" 'BEGIN{printf "%.1f", (l == 0 ? 0 : 100.0 * h / l)}'
    }
    summary="src/replication lines $(cov_rates "$repl_lh" "$repl_lf")% (${repl_lh}/${repl_lf}); \
new-files $(cov_rates "$new_lh" "$new_lf")% (${new_lh}/${new_lf})"
    replica_summary="src/bustub_replica lines $(cov_rates "$replica_lh" "$replica_lf")% (${replica_lh}/${replica_lf}); \
combined $(cov_rates "$comb_lh" "$comb_lf")% (${comb_lh}/${comb_lf})"

    # 门禁 1：历史口径总行覆盖（src/replication）≥ COV_LINE_GATE。
    repl_gate_ok=$(awk -v h="$repl_lh" -v l="$repl_lf" -v gate="$COV_LINE_GATE" \
      'BEGIN{print (l > 0 && 100.0 * h / l >= gate) ? 1 : 0}')
    # 门禁 2：P6/P7 新增源文件行覆盖 ≥ COV_NEW_FILE_GATE。
    new_gate_ok=$(awk -v h="$new_lh" -v l="$new_lf" -v gate="$COV_NEW_FILE_GATE" \
      'BEGIN{print (l > 0 && 100.0 * h / l >= gate) ? 1 : 0}')

    if [ "$cov_rc" -eq 0 ]; then
      record "coverage" "$summary"
      record "coverage detail" "$replica_summary"
    else
      record "coverage" "FAILED"
      FAILED=1
    fi
    if [ "$repl_gate_ok" -eq 1 ] && [ "$new_gate_ok" -eq 1 ]; then
      record "coverage gate" "PASS (line >=${COV_LINE_GATE}%, new-files >=${COV_NEW_FILE_GATE}%)"
    else
      record "coverage gate" "FAILED (line >=${COV_LINE_GATE}%: ${repl_gate_ok}; new-files >=${COV_NEW_FILE_GATE}%: ${new_gate_ok})"
      FAILED=1
    fi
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
