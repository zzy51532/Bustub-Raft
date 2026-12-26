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
# 方向一 C5/C7：既有 54 个 target 逐字保留，另纳入崩溃矩阵/读一致性/快照安装原子性/
# 恢复确定性/term-vote-lease/SQL RPC 版本 9 个 target（crash_points_test /
# crash_matrix_smoke_test / wal_ack_durability_test / query_read_index_test /
# snapshot_atomicity_test / install_atomicity_test / recovery_determinism_test /
# term_vote_lease_safety_test / sql_rpc_version_test），共 63 个 target；
# 阶段 16→18（+`crash matrix gate`：quick/full 都跑；+`crash matrix (POSIX real-crash)`：仅 full）。
# 方向一 P0-5（docs/整合/37 §2 P0-5）：新增 recovery_e2e_test（崩溃→重启→查询→快照→PITR
# 端到端），共 64 个 target；另新增 `dir1 static gate` 阶段（scripts/linux/verify_dir1.sh：
# P0 文件 / 28 崩溃点 / 61 API / disk 25 / wire / readyz / CI 接线）。
# P1-4（docs/整合/40 §P1-4）：既有 64 个 target 全部保留，另纳入 P1-3 的 archive_metrics_test
# （归档指标/RPO 看板），共 65 个 target；format 阶段改为真实 clang-format 门禁（不再 skip，
# 见 scripts/linux/format_check.sh / install_clang_format.sh）。
# P2-4（docs/整合/_drafts/49c_readability_p2.md §5）：legacy ReplicatedWal harness 迁入
# src/legacy/replication/ 并由 BUSTUB_ENABLE_LEGACY_REPLICATION 控制构建。默认构建翻 OFF：
# 既有 66 个 target 中 8 个 legacy target（log_replication_test / replication_concurrency_test /
# wal_file_test / idempotency_test / election_test / snapshot_test / partition_test /
# compaction_test，共 35 用例）移出默认 TARGETS（66→58）；legacy job 由
# scripts/linux/ci_legacy.sh（-DBUSTUB_ENABLE_LEGACY_REPLICATION=ON，build-legacy）在 full 里
# 单独跑，quick 不阻塞；默认构建另有 legacy decoupling 静态断言（OFF + 无 legacy target/符号）。
# M1：新增 4 个成员模式 gtest（membership_test / membership_raft_test / membership_snapshot_test /
# membership_e2e_test），既有 58 个 target 全部保留（58→62）。
# M2：新增 2 个 joint/恢复测试 target（membership_joint_test / membership_recovery_test），62→64。
# M3：新增 1 个 remove/replace/retired 测试 target（membership_retire_test），64→65；
# 同时扩展 membership_test / membership_recovery_test / membership_e2e_test 用例。
# M4：新增 2 个 target（membership_capability_test：能力协商/门禁/错误码单测；
# membership_sql_e2e_test：真实 bustub-replica SQL 成员模式 e2e），65→67；
# 同时扩展 membership_recovery_test（并发 Propose 下的配置追加/恢复回归）。
# M5：新增 1 个 target（membership_crash_points_test：M-1…M-6 六点真崩矩阵），67→68；
# 旧 28 点 crash_points_test 不变。
# 2026-12-25 C++ 方向实践（HttpServer epoll/worker pool + event-driven SQL ingress）：
# +5 个 http_server_io* target（23 例）+ http_server_worker_pool_test（15 例）
# +3 个 sql_ingress* target（25 例），共 +9 target / +63 例，68→77；用例总数 639→702。
TARGETS=(tcp_robustness_test replication_protocol_test durability_test snapshot_state_test chunked_snapshot_test log_store_test symmetric_raft_test metrics_test startup_test fault_injection_test file_util_test wal_record_test log_test auth_test multi_node_test crash_matrix_test append_batch_test prevote_test fault_rpc_test linearizability_test cluster_faults_test dst_test wal_log_test sql_command_test sql_state_machine_test raft_state_test raft_node_test raft_p0_regression_test transport_port_test sql_replica_service_test replica_config_test replica_builder_test replica_app_test replica_embedded_test replica_no_setter_after_start_test replica_sql_e2e_test log_recovery_test s4_lifecycle_regression_test object_store_test snapshot_archiver_test wal_archive_test replica_archive_service_test archive_coordinator_test wal_timeline_test s3_internal_test s3_sigv4_test crash_points_test crash_matrix_smoke_test wal_ack_durability_test query_read_index_test status_test snapshot_atomicity_test install_atomicity_test recovery_determinism_test term_vote_lease_safety_test sql_rpc_version_test recovery_e2e_test archive_metrics_test membership_test membership_raft_test membership_snapshot_test membership_e2e_test membership_joint_test membership_recovery_test membership_retire_test membership_capability_test membership_sql_e2e_test membership_crash_points_test http_server_io_test http_server_io_functional_test http_server_io_concurrency_test http_server_io_limits_test http_server_io_lifecycle_test http_server_worker_pool_test sql_ingress_test sql_ingress_runtime_test sql_ingress_replica_test)
# P2-4：legacy harness 的 8 个 target / 35 用例（BUSTUB_ENABLE_LEGACY_REPLICATION=ON 才有）。
# 默认 TARGETS 不含它们；full CI 由 scripts/linux/ci_legacy.sh 单独构建+运行，quick 不阻塞。
LEGACY_TARGETS=(log_replication_test replication_concurrency_test wal_file_test idempotency_test \
                election_test snapshot_test partition_test compaction_test)
# P4c 覆盖率门禁口径（与 docs/整合/31_Phase7_P4c_coverage.md 对齐）：
#   - 总行覆盖：src/replication（历史 83.7% 基线口径，Phase 5 起沿用）；
#   - 新增文件：P6/P7 新增源码（不含 P3 的 S3 后端共享层：默认 OFF 构建下其中
#     真实后端专用行不可达，单独在 object_store/s3 测试里按编译开关验证）；
#   - src/bustub_replica 与合并口径只报告、不设门禁（不在历史基线内）。
COV_LINE_GATE=83.7
COV_NEW_FILE_GATE=80.0
NEW_FILES=(src/replication/status.cpp src/replication/object_store.cpp src/replication/local_object_store.cpp src/replication/s3_object_store.cpp src/replication/snapshot_archiver.cpp src/replication/wal_archive.cpp src/replication/wal_timeline.cpp src/bustub_replica/archive_coordinator.cpp src/bustub_replica/replica_archive_service.cpp)
FAILED=0
declare -a SUMMARY=()

record() { SUMMARY+=("$(printf '%-22s %s' "$1" "$2")"); }
step() { printf '\n== %s ==\n' "$1"; }

build_targets() {
  local dir="$1"
  cmake --build "$dir" -j"$(nproc)" --target "${TARGETS[@]}" >"/tmp/ci_build_${dir//\//_}.log" 2>&1
}

# 方向一 C7（docs/整合/33 R-D1-03 / G8）：既有 flake 用例隔离。
# 这 3 个用例在"多 target 连续跑"时偶发时序 hang（120s watchdog abort，例如
# `replica_no_setter_after_start_test` 的 propose 前 stage），单独复跑稳定通过
# （证据：artifacts/ci/dir1_c7/logs/flake_note.log）。按 doc33 R-D1-03 的口径
# "flake 用例重复跑 ≥3 次才判"：最多 3 次，**全失败才判 FAILED**，重试写日志；
# 不删用例、不改断言、不降低断言强度。sanitizer 阶段保持单次严格（失败即真问题）。
#
# P1-4（docs/整合/40 §P1-4.1）复现与处置（每次独立 TMPDIR，30–50 次/目标，
# 证据与全线程栈见 artifacts/p1_4/REPORT.md 与 artifacts/p1_4/flake/）：
#   - replica_no_setter_after_start_test：1/40、2/50 命中 120s watchdog hang，栈显示 main
#     线程等 apply_mutex_、raft 线程持 apply_mutex_ 后卡在 StateMachineHost::ApplyBatch 的
#     host latch_。根因在产品侧：运行期 SetStateMachine 会替换/析构 StateMachineHost，与
#     raft 线程并发 ApplyBatch 竞争（测试侧 WaitUntil 无法消除），**保留重试隔离**；
#   - cluster_faults_test：0/40；已把 leader 判据收紧为"LEADER 且 CurrentTermCommitted"
#     （避免刚选出即被更高 term 降级），吞吐抖动允许重试、最终仍要求成功；
#   - chunked_snapshot_test：1/40 命中 step_down higher term → propose 1 failed；同样修
#     leader 稳定性判据 + 提交重试（最终断言不放水），修复后 idle 50/50、负载 30/30 通过，
#     因此**不进入**重试表（新增 flake 必须先修）。
FLAKY_TARGETS=(replica_no_setter_after_start_test cluster_faults_test replica_sql_e2e_test)
FLAKY_ATTEMPTS=3

is_flaky_target() {
  local candidate="$1" target
  for target in "${FLAKY_TARGETS[@]}"; do
    if [ "$target" = "$candidate" ]; then
      return 0
    fi
  done
  return 1
}

# 跑单个 target（含 flake 重试）；日志路径 <log_path>；成功返回 0。
run_one_target() {
  local dir="$1" prefix="$2" target="$3" log_path="$4"
  local attempt=1
  while :; do
    if "./$dir/test/$target" --gtest_brief=1 >"$log_path" 2>&1; then
      if [ "$attempt" -gt 1 ]; then
        echo "  FLAKY-RETRY: $dir/test/$target 第 $attempt/$FLAKY_ATTEMPTS 次通过（前 $((attempt - 1)) 次失败已登记）"
      fi
      return 0
    fi
    if ! is_flaky_target "$target" || [ "$attempt" -ge "$FLAKY_ATTEMPTS" ]; then
      return 1
    fi
    attempt=$((attempt + 1))
    echo "  FLAKY-RETRY: $dir/test/$target 第 $((attempt - 1)) 次失败，重试（$attempt/$FLAKY_ATTEMPTS）"
  done
}

run_tests() {
  local dir="$1" prefix="$2"
  local rc=0
  for target in "${TARGETS[@]}"; do
    if ! run_one_target "$dir" "$prefix" "$target" "/tmp/ci_${prefix}_${target}.log"; then
      echo "  FAILED: $dir/test/$target (see /tmp/ci_${prefix}_${target}.log)"
      rc=1
    fi
  done
  return "$rc"
}

# ---------------------------------------------------------------- 1. 常规构建
step "build (RelWithDebInfo)"
if build_targets build-linux; then
  # P0-5：recovery_e2e_test 的 PITR 子用例是**进程级** e2e，需要真实 `bustub-pitr` CLI。
  # 在单测阶段之前构建它，并通过 BUSTUB_PITR_BIN 传给 gtest（构建失败只降级为 SKIP，
  # 不影响其它 63 个 target 的判定）。
  if cmake --build build-linux -j"$(nproc)" --target bustub-pitr >/tmp/ci_build_pitr.log 2>&1; then
    export BUSTUB_PITR_BIN="$ROOT/build-linux/bin/bustub-pitr"
    record "build (pitr cli)" "ok"
  else
    record "build (pitr cli)" "WARN"
    echo "  WARNING: bustub-pitr 构建失败；recovery_e2e_test 的 PITR 子用例将 GTEST_SKIP"
    tail -10 /tmp/ci_build_pitr.log
  fi
  record "build" "ok"
else
  record "build" "FAILED"
  tail -30 /tmp/ci_build_build-linux.log
  exit 1
fi

# M1：membership_e2e_test 需要真实 replicationd/raftctl 二进制（测试 target 本身不产出它们）。
# M4：membership_sql_e2e_test 需要真实 bustub-replica（owned SQL runtime）与 raftctl。
if cmake --build build-linux -j"$(nproc)" --target replicationd raftctl bustub-replica >/tmp/ci_build_tools.log 2>&1; then
  record "build (tools)" "ok"
else
  record "build (tools)" "FAILED"
  FAILED=1
  tail -20 /tmp/ci_build_tools.log
fi

# ---------------------------------------------------------------- 1.5 legacy decoupling（P2-4）
# 默认构建必须是 OFF：生产 target 不生成 legacy 库/8 个 legacy 测试，libbustub.a 不含
# ReplicatedWal / AttachReplicatedWal / ReplicatedLogPort 任何符号（P2-4 L3/L4 验收；
# 与 docs/整合/_drafts/49c_readability_p2.md §5.2 目标态对应）。只读检查，秒级。
step "legacy decoupling (default OFF)"
legacy_rc=0
legacy_opt=$(grep -E '^BUSTUB_ENABLE_LEGACY_REPLICATION:' "$ROOT/build-linux/CMakeCache.txt" 2>/dev/null | cut -d= -f2)
if [ "$legacy_opt" != "OFF" ]; then
  echo "  FAILED: BUSTUB_ENABLE_LEGACY_REPLICATION=${legacy_opt:-<missing>}（默认构建要求 OFF）"
  legacy_rc=1
fi
legacy_help=$(cmake --build "$ROOT/build-linux" --target help 2>/dev/null || true)
case "$legacy_help" in
  *bustub_legacy_replication*)
    echo "  FAILED: 默认构建仍存在 bustub_legacy_replication target"
    legacy_rc=1
    ;;
esac
for legacy_target in "${LEGACY_TARGETS[@]}"; do
  if [ -e "$ROOT/build-linux/test/$legacy_target" ]; then
    echo "  FAILED: 默认构建仍产出 legacy 测试 $legacy_target"
    legacy_rc=1
  fi
done
LEGACY_LIB="$ROOT/build-linux/lib/libbustub.a"
if [ -f "$LEGACY_LIB" ]; then
  # 注意：CI 开了 pipefail，`nm | grep -q` 会因 grep 提前退出把 nm 变成 SIGPIPE(141)，
  # 在"含 legacy 符号"时反而判成未命中；这里先完整收集输出再用 case 匹配。
  legacy_syms=$(nm -C "$LEGACY_LIB" 2>/dev/null | grep -E 'ReplicatedWal|AttachReplicatedWal|ReplicatedLogPort' || true)
  if [ -n "$legacy_syms" ]; then
    echo "  FAILED: libbustub.a 仍含 legacy 符号（ReplicatedWal/AttachReplicatedWal/ReplicatedLogPort）"
    echo "$legacy_syms" | head -5 | sed 's/^/    /'
    legacy_rc=1
  fi
else
  echo "  FAILED: 缺少 $LEGACY_LIB"
  legacy_rc=1
fi
if [ "$legacy_rc" -eq 0 ]; then
  record "legacy decoupling" "ok (OFF + no legacy target/symbol)"
else
  record "legacy decoupling" "FAILED"
  FAILED=1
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

# ---------------------------------------------------------------- 2.7 格式化检查（C12 / P1-4）
# P1-4 起 format 阶段**真实执行**（不再以"未安装"为由 skip）：
#   1) scripts/linux/install_clang_format.sh：免 root 安装固定版本 clang-format 19.1.5
#      （与仓库历史格式化版本一致，跨版本会误报）；
#   2) scripts/linux/format_check.sh：ratchet 门禁——clean 基线文件每次必检、debt 历史欠账
#      内容变了必须还账、新文件必须干净；只在复制/副本层范围检查，避免全仓大规模重排。
# 任一失败都判 FAILED（工具装不上也算失败，不再静默跳过）。
step "format check"
format_tool_log=/tmp/ci_format_tool.log
format_check_log=/tmp/ci_format_check.log
if bash "$ROOT/scripts/linux/install_clang_format.sh" >"$format_tool_log" 2>&1 &&
  bash "$ROOT/scripts/linux/format_check.sh" >"$format_check_log" 2>&1; then
  record "format check" "ok (real, clang-format 19.1.5)"
  tail -1 "$format_check_log" | sed 's/^/  /'
else
  record "format check" "FAILED"
  FAILED=1
  tail -20 "$format_tool_log" | sed 's/^/  /'
  tail -40 "$format_check_log" 2>/dev/null | sed 's/^/  /'
fi

# ---------------------------------------------------------------- 2.72 代码形状 + 命名 + C1 门禁（P2-5a/P2-5c；quick/full 都跑）
# 只读、秒级，串接 3 个脚本（任一失败即本阶段 FAILED）：
#   1) code_shape_check.sh：新/改动文件函数 <= 120 行、嵌套 <= 3、文件 <= 1000 行（硬失败），
#      std::string *error / TODO 只提示；存量债务按 code_shape_baseline.json ratchet 豁免；
#   2) naming_check.sh（P2-5c，49c §6.5）：类型 PascalCase / 常量与枚举值 kCamel / 函数
#      PascalCase / 变量 snake_case / 命名空间 lower_snake / 文件名 snake_case，只卡
#      新增文件/新增符号（存量债按 naming_baseline.json allowlist 豁免）；
#   3) c1_static_gate.sh（P2-5c，49c §6.6）：src/** 不 include test/support/crash_point.h、
#      不引用 crash_point 测试符号（注释里的规则说明不算违规）。
step "code shape gate"
if bash "$ROOT/scripts/readability/code_shape_check.sh" --check >/tmp/ci_code_shape.log 2>&1 &&
  bash "$ROOT/scripts/readability/naming_check.sh" --check >>/tmp/ci_code_shape.log 2>&1 &&
  bash "$ROOT/scripts/readability/c1_static_gate.sh" >>/tmp/ci_code_shape.log 2>&1; then
  record "code shape gate" "ok (shape + naming + C1)"
  tail -1 /tmp/ci_code_shape.log | sed 's/^/  /'
else
  record "code shape gate" "FAILED"
  FAILED=1
  tail -40 /tmp/ci_code_shape.log | sed 's/^/  /'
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

# ---------------------------------------------------------------- 2.76 方向一 P0 静态门禁（P0-5；quick/full 都跑）
# 只读、秒级。检查：① P0 交付/证据文件存在；② 28 个崩溃点登记（唯一/五类/3 个等价覆盖/
# doc34/CI）；③ 61 兼容 API 逐字不变；④ disk 25 文件 sha256 不变；⑤ wire 常量不变；
# ⑥ /readyz 两入口统一判定 + 正常/FENCE/未选主测试存在；⑦ CI 接线（本阶段 + recovery_e2e_test）。
step "dir1 static gate"
if bash "$ROOT/scripts/linux/verify_dir1.sh" --static-only >/tmp/ci_dir1_static.log 2>&1; then
  record "dir1 static gate" "ok"
else
  record "dir1 static gate" "FAILED"
  FAILED=1
  tail -40 /tmp/ci_dir1_static.log
fi

# ---------------------------------------------------------------- 2.76 崩溃矩阵门禁（方向一 C5/C7；quick/full 都跑）
# 只读、秒级。检查：① 28 个崩溃点在 crash_points_test.cpp 的登记表里逐点存在；
# ② 其中"无法真崩"的等价覆盖点恰好 3 个（P-4/P-5/F-5，必须显式写明原因）；
# ③ doc34 仍按 P6/F6/S5/I7/A4 逐点登记；④ 崩溃矩阵 target 全部在 TARGETS 里。
# M5 追加：⑤ membership_crash_points_test.cpp 登记 M-1..M-6 恰 6 行且唯一；
# ⑥ doc34 追加 M 类 >=6 行；⑦ membership_crash_points_test 在 TARGETS / 矩阵 target 内。
step "crash matrix gate"
crash_gate_rc=0
CRASH_BIN="$ROOT/build-linux/test/crash_points_test"
CRASH_MATRIX_TARGETS=(crash_points_test crash_matrix_test crash_matrix_smoke_test wal_ack_durability_test \
                      snapshot_atomicity_test install_atomicity_test recovery_determinism_test \
                      membership_crash_points_test)
if [ ! -x "$CRASH_BIN" ]; then
  echo "  FAILED: missing $CRASH_BIN"
  crash_gate_rc=1
else
  crash_cases=$("$CRASH_BIN" --gtest_list_tests 2>/dev/null | grep -cE "^  ")
  if [ "${crash_cases:-0}" -lt 28 ]; then
    echo "  FAILED: crash_points_test cases=${crash_cases:-0} (< 28)"
    crash_gate_rc=1
  fi
fi
crash_matrix_rows=$(grep -cE '^    \{CrashPointId::k(P|F|S|I|A)[0-9],' \
  "$ROOT/test/recovery/crash_points_test.cpp" 2>/dev/null || true)
crash_equiv_rows=$(grep -cE '^    \{CrashPointId::k[PFSIA][0-9], .*, false,' \
  "$ROOT/test/recovery/crash_points_test.cpp" 2>/dev/null || true)
if [ "${crash_matrix_rows:-0}" -ne 28 ]; then
  echo "  FAILED: kPointStatus rows=${crash_matrix_rows:-0} (expected 28)"
  crash_gate_rc=1
fi
if [ "${crash_equiv_rows:-0}" -ne 3 ]; then
  echo "  FAILED: equivalence rows=${crash_equiv_rows:-0} (expected 3: P-4/P-5/F-5)"
  crash_gate_rc=1
fi
crash_m_rows=$(grep -cE '^    \{CrashPointId::kM[0-9],' \
  "$ROOT/test/recovery/membership_crash_points_test.cpp" 2>/dev/null || true)
crash_m_unique=$(grep -oE '^    \{CrashPointId::kM[0-9],' \
  "$ROOT/test/recovery/membership_crash_points_test.cpp" 2>/dev/null | sort -u | wc -l | tr -d '[:space:]' || true)
if [ "${crash_m_rows:-0}" -ne 6 ] || [ "${crash_m_unique:-0}" -ne 6 ]; then
  echo "  FAILED: membership M rows=${crash_m_rows:-0} unique=${crash_m_unique:-0} (expected 6: M-1..M-6)"
  crash_gate_rc=1
fi
for spec in "P:6" "F:6" "S:5" "I:7" "A:4"; do
  category="${spec%%:*}"; expected="${spec##*:}"
  actual=$(grep -cE "\\| ${category}-[0-9]+ \\|" "$ROOT/docs/整合/34_崩溃矩阵与恢复语义.md" 2>/dev/null || true)
  if [ "${actual:-0}" -lt "$expected" ]; then
    echo "  FAILED: doc34 ${category} rows=${actual:-0} (< $expected)"
    crash_gate_rc=1
  fi
done
doc34_m=$(grep -cE '\| M-[0-9]+ \|' "$ROOT/docs/整合/34_崩溃矩阵与恢复语义.md" 2>/dev/null || true)
if [ "${doc34_m:-0}" -lt 6 ]; then
  echo "  FAILED: doc34 M rows=${doc34_m:-0} (< 6)"
  crash_gate_rc=1
fi
for target in "${CRASH_MATRIX_TARGETS[@]}"; do
  case " ${TARGETS[*]} " in
    *" $target "*) ;;
    *) echo "  FAILED: $target missing from TARGETS"; crash_gate_rc=1 ;;
  esac
done
if [ "$crash_gate_rc" -eq 0 ]; then
  record "crash matrix gate" "ok (28 legacy pts: 25 real + 3 eq; M-1..M-6: 6 real)"
else
  record "crash matrix gate" "FAILED"
  FAILED=1
fi

# ---------------------------------------------------------------- 2.77 崩溃矩阵真崩（方向一 C5；仅 full）
# fork+_exit(9) 真崩 + 父进程恢复断言的 target 再单独跑一遍（与单测阶段同样的 binary，
# 单独阶段便于在汇总表里一眼看到"崩溃矩阵绿"，并在日志里保留独立证据）。
if [ "$QUICK" -eq 0 ]; then
  step "crash matrix (POSIX real-crash)"
  crash_rc=0
  for target in "${CRASH_MATRIX_TARGETS[@]}"; do
    if ! "./build-linux/test/$target" --gtest_brief=1 >"/tmp/ci_crash_${target}.log" 2>&1; then
      echo "  FAILED: build-linux/test/$target (see /tmp/ci_crash_${target}.log)"
      crash_rc=1
    fi
  done
  if [ "$crash_rc" -eq 0 ]; then
    record "crash matrix" "ok (8 targets)"
  else
    record "crash matrix" "FAILED"
    FAILED=1
  fi
fi

# ---------------------------------------------------------------- 2.79 legacy replication job（P2-4；仅 full）
# 默认构建 OFF 后，35 个 legacy 用例不再进默认 TARGETS；本阶段用独立 build-legacy 配置
# （-DBUSTUB_ENABLE_LEGACY_REPLICATION=ON）构建 8 个 legacy target 并运行，保证它们仍有
# CI 覆盖。quick 不跑（49c §5.3 L5：legacy job 作为 nightly/手动，不阻塞 quick）。
if [ "$QUICK" -eq 0 ]; then
  step "legacy replication job (ON)"
  if bash "$ROOT/scripts/linux/ci_legacy.sh" >/tmp/ci_legacy.log 2>&1; then
    record "legacy job" "ok (8 targets / 35 cases, build-legacy ON)"
    tail -2 /tmp/ci_legacy.log | sed 's/^/  /'
  else
    record "legacy job" "FAILED"
    FAILED=1
    tail -40 /tmp/ci_legacy.log
  fi
fi

# ---------------------------------------------------------------- 2.8 在线备份验证（目标 B 短周期项）
step "online backup"
# WHY /tmp：默认 WORK_DIR 在仓库 artifacts/ 下时，WSL 的 /mnt/c（drvfs）上
# snapshot 发布 rename 偶发 Permission denied；把在线备份的临时工作目录放到 ext4。
backup_work="$(mktemp -d /tmp/ci-backup-verify.XXXXXX)"
if BUILD_DIR="$ROOT/build-linux" WORK_DIR="$backup_work" \
  bash "$ROOT/scripts/linux/verify_backup.sh" >/tmp/ci_backup.log 2>&1; then
  record "online backup" "ok"
else
  record "online backup" "FAILED"
  FAILED=1
  tail -40 /tmp/ci_backup.log
fi
rm -rf "$backup_work"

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
  python3 "$ROOT/scripts/linux/pitr_test.py" --generate --build-dir "$ROOT/build-linux" >/tmp/ci_pitr.log 2>&1; then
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
    # 成员 e2e 测试按可执行文件同级的 ../bin 查找工具。coverage 构建默认只编译 TARGETS，
    # 这里显式构建它们依赖的工具，否则 membership_e2e_test / membership_sql_e2e_test
    # 会因找不到 replicationd/raftctl/bustub-replica 而失败并缺失覆盖数据。
    if ! cmake --build build-cov -j"$(nproc)" --target replicationd raftctl bustub-replica \
      >/tmp/ci_cov_tools.log 2>&1; then
      cov_rc=1
    fi
    # 与单测阶段同一套 flake 重试口径（doc33 R-D1-03）：既有 3 个 flake target 重试，其余单次严格。
    for target in "${TARGETS[@]}"; do
      run_one_target "build-cov" "cov" "$target" "/tmp/ci_cov_${target}.log" || cov_rc=1
    done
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

# ---------------------------------------------------------------- 2.95 chaos smoke（quick；第 2 周接线）
# 只跑 healthy（seed=1）：真实 3 个 replicationd + 6 个 net_proxy + chaos-client，
# 校验 lincheck 通过且集群收敛。用临时目录，绝不写 artifacts/；成功清理，
# 失败保留 out（report/logs）并打印日志尾部。无重试（失败就是失败）。
if [ "$QUICK" -eq 1 ]; then
  step "chaos smoke"
  chaos_root="$(mktemp -d /var/tmp/ci-chaos.XXXXXX)"
  chaos_work="$chaos_root/work"
  chaos_out="$chaos_root/healthy-s1"
  mkdir -p "$chaos_work" "$chaos_out"
  chaos_rc=0
  if cmake --build build-linux -j"$(nproc)" --target chaos-client lincheck replicationd raftctl \
      >/tmp/ci_chaos_build.log 2>&1; then
    if python3 "$ROOT/scripts/chaos/run_chaos.py" --scenario healthy --seed 1 \
        --build-dir "$ROOT/build-linux" --work-root "$chaos_work" --out "$chaos_out" \
        >/tmp/ci_chaos.log 2>&1; then
      record "chaos smoke" "ok (healthy seed=1)"
      rm -rf "$chaos_root"
    else
      chaos_rc=1
    fi
  else
    chaos_rc=2
  fi
  if [ "$chaos_rc" -ne 0 ]; then
    record "chaos smoke" "FAILED"
    FAILED=1
    if [ "$chaos_rc" -eq 1 ]; then
      echo "  FAILED: chaos smoke healthy seed=1 (out kept at $chaos_out; log /tmp/ci_chaos.log)"
      tail -20 /tmp/ci_chaos.log | sed 's/^/  /'
    else
      echo "  FAILED: chaos smoke build (chaos-client/lincheck/replicationd/raftctl; log /tmp/ci_chaos_build.log)"
      tail -20 /tmp/ci_chaos_build.log | sed 's/^/  /'
      rm -rf "$chaos_root"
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
