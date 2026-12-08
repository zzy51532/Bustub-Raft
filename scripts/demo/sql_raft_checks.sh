#!/usr/bin/env bash
# =============================================================================
# scripts/demo/sql_raft_checks.sh — SQL 与 Raft 结合专项检查（3 幕）
#
# 与 showcase_system.sh 的 5 幕互补：
#   1 启动 3 节点
#   2 事务 BEGIN/COMMIT/ABORT + read-your-writes + follower read + apply lag
#   3 kill follower / kill leader / 重启追平 + 三节点 apply lag + 无残留
#
# 只用真实二进制；不创建第二张表（避免把“多表快照”问题混进本专项）。
# =============================================================================
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=./showcase_system.sh
source "$SCRIPT_DIR/showcase_system.sh"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
BIN_DIR="$BUILD_DIR/bin"
REPLICA="$BIN_DIR/bustub-replica"
SQLCLIENT="$BIN_DIR/bustub-sql-client"
RAFTCTL="$BIN_DIR/raftctl"
PITR="$BIN_DIR/bustub-pitr"

usage() {
  cat <<'EOF'
用法: bash scripts/demo/sql_raft_checks.sh [选项]

3 幕：启动 3 节点 → 事务/follower 读/apply lag → 故障切换/追平/无残留。

选项:
  --ci                 无颜色；人类输出走 stderr；stdout 只输出一行 JSON
  --keep               成功也保留现场
  --base-port <P>      固定端口
  --out <dir>          输出 demo.json / summary.md
  --deadline <秒>      总时长上限（默认 120）
  --pace <秒>          每幕停顿（默认 0.2；--ci 强制 0）
  --timeout <秒>       单步等待超时（默认 15）
  -h, --help
EOF
}

parse_args() {
  SCENARIO="sql_checks"
  CI=0
  KEEP=0
  PACE=0.2
  STEP_TIMEOUT=15
  DEADLINE_S=120
  BASE_PORT=0
  OUT_DIR=""
  INJECT_FAIL="none"
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --ci) CI=1; PACE=0; CLR_OFF=1; shift ;;
      --keep) KEEP=1; shift ;;
      --base-port) BASE_PORT="${2:-}"; shift 2 ;;
      --base-port=*) BASE_PORT="${1#*=}"; shift ;;
      --out) OUT_DIR="${2:-}"; shift 2 ;;
      --out=*) OUT_DIR="${1#*=}"; shift ;;
      --deadline) DEADLINE_S="${2:-}"; shift 2 ;;
      --deadline=*) DEADLINE_S="${1#*=}"; shift ;;
      --pace) PACE="${2:-}"; shift 2 ;;
      --pace=*) PACE="${1#*=}"; shift ;;
      --timeout) STEP_TIMEOUT="${2:-}"; shift 2 ;;
      --timeout=*) STEP_TIMEOUT="${1#*=}"; shift ;;
      --no-color) CLR_OFF=1; shift ;;
      -h | --help) usage; exit 0 ;;
      *) echo "sql_raft_checks: 未知参数: $1" >&2; usage >&2; exit 2 ;;
    esac
  done
  if [[ -n "$OUT_DIR" && "$OUT_DIR" != /* ]]; then OUT_DIR="$ROOT/$OUT_DIR"; fi
  return 0
}

sql_stdin() { printf '%s\n' "$@" | timeout 30 "$SQLCLIENT" --ports "$SQL_PORTS"; }
sql_follower() { timeout 30 "$SQLCLIENT" --ports "$SQL_PORTS" --read-follower --sql "$1"; }

# ── 幕 1：启动 ──────────────────────────────────────────────────────────────
act1_start() {
  step_begin 1 start_cluster "启动 3 节点"
  act "启动 3 个真实 bustub-replica（raft=${PORTS[*]} metrics=${METRICS[*]}）"
  local i ready=0 lp l commit=""
  for i in 0 1 2; do start_node "$i"; done
  for i in 0 1 2; do
    if wait_readyz "${METRICS[$i]}"; then ready=$((ready + 1)); fi
  done
  assert_eq "readyz_3_of_3" "3" "$ready"
  if [[ "$ready" -ne 3 ]]; then fatal "3 节点未全部 ready"; return 1; fi
  lp="$(wait_leader)"
  assert_ok "leader_elected" "$?"
  if [[ -z "$lp" ]]; then fatal "没有 leader"; return 1; fi
  l="$(leader_idx "$lp")" || l=""
  for i in $(seq 1 100); do
    commit="$(metric_int "${METRICS[$l]}" raft_commit_index)"
    [[ "$commit" =~ ^[0-9]+$ && "$commit" -ge 1 ]] && break
    sleep 0.1
  done
  assert_ge "leader_commit_ge_1" "${commit:-0}" 1
  obs "leader" "node$l term=$(status_leader_term) commit=${commit:-?}"
  return 0
}

# ── 幕 2：事务 / follower 读 / apply lag ─────────────────────────────────────
act2_txn_read() {
  step_begin 2 sql_txn_read "事务 / follower 读 / apply lag"
  act "CREATE demo → BEGIN/INSERT/COMMIT → ABORT → read-your-writes → follower read → 三节点 apply_lag"
  local out rc count sum follower_count i lag all_lag=1
  out="$(sql_all 'CREATE TABLE demo(v int);')"
  rc=$?
  assert_ok "create_table_rc" "$rc"
  assert_contains "create_table_ok" "$out" "OK"
  if [[ "$rc" -ne 0 ]]; then fatal "CREATE TABLE 失败"; return 1; fi

  out="$(sql_stdin 'BEGIN;' 'INSERT INTO demo VALUES (100);' 'INSERT INTO demo VALUES (101);' 'COMMIT;')"
  rc=$?
  assert_ok "txn_commit_rc" "$rc"
  assert_contains "txn_commit_ok" "$out" "OK"
  if [[ "$rc" -ne 0 ]]; then fatal "事务 COMMIT 失败"; return 1; fi
  count="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  sum="$(sql_scalar_retry 'SELECT SUM(v) FROM demo;')"
  assert_eq "txn_count_2" "2" "$count"
  assert_eq "txn_sum_201" "201" "$sum"
  if [[ "$count" != "2" || "$sum" != "201" ]]; then fatal "事务结果 COUNT=$count SUM=$sum"; return 1; fi

  out="$(sql_stdin 'BEGIN;' 'INSERT INTO demo VALUES (999);' 'ABORT;')"
  rc=$?
  assert_ok "txn_abort_rc" "$rc"
  count="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  assert_eq "txn_abort_no_extra" "2" "$count"

  out="$(sql_all 'INSERT INTO demo VALUES (102);')"
  rc=$?
  assert_ok "ryw_insert_rc" "$rc"
  count="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  assert_eq "ryw_count_3" "3" "$count"

  follower_count="$(sql_follower 'SELECT COUNT(*) FROM demo;' 2>/dev/null | sed -n '1p' | tr -d '[:space:]')"
  assert_eq "follower_read_count_3" "3" "${follower_count:-}"
  if [[ "${follower_count:-}" != "3" ]]; then
    _out "  follower read 输出: $(sql_follower 'SELECT COUNT(*) FROM demo;' 2>&1 | head -3)"
  fi

  for i in 0 1 2; do
    lag="$(metric_int "${METRICS[$i]}" raft_apply_lag)"
    [[ "$lag" == "0" ]] || all_lag=0
  done
  assert_eq "all_nodes_apply_lag_0" "1" "$all_lag"
  obs "rows" "COUNT=$count SUM=$sum follower=$follower_count"
  obs "apply_lag" "all_nodes=$all_lag"
  return 0
}

# ── 幕 3：故障切换 / 追平 / 无残留 ──────────────────────────────────────────
act3_failover() {
  step_begin 3 failover "故障切换 / 追平 / 无残留"
  act "kill follower → 2/3 写 → 重启追平 → kill leader → 新 leader → 重启旧 leader → 三节点 apply_lag"
  local lp l f old_term new_term nl count i lag all_lag=1
  old_term="$(status_max_term)"
  lp="$(leader_port 2>/dev/null || true)"
  l="$(leader_idx "$lp")" || l=""
  if [[ -z "$l" || -z "$old_term" ]]; then fatal "读不到 leader/term"; return 1; fi
  f=$(((l + 1) % 3))

  kill_node9 "$f"
  sleep 0.2
  assert_eq "alive_2_of_3" "2" "$(alive_nodes_count)"
  for i in $(seq 200 204); do sql_all "INSERT INTO demo VALUES ($i);" >/dev/null 2>&1 || true; done
  count="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  assert_eq "quorum_write_count_8" "8" "$count"
  if [[ "$count" != "8" ]]; then fatal "2/3 写入后 COUNT=$count"; return 1; fi

  start_node "$f"
  wait_readyz "${METRICS[$f]}"; assert_ok "follower_readyz" "$?"
  wait_log 10 >/dev/null; assert_ok "follower_catchup" "$?"

  lp="$(leader_port 2>/dev/null || true)"
  l="$(leader_idx "$lp")" || l=""
  kill_node9 "$l"
  lp="$(wait_leader 25)"
  assert_ok "new_leader" "$?"
  if [[ -z "$lp" ]]; then fatal "新 leader 超时"; return 1; fi
  nl="$(leader_idx "$lp")" || nl=""
  assert_ne "new_leader_differs" "$l" "$nl"
  new_term="$(status_max_term)"
  assert_ge "term_increased" "${new_term:-0}" "$((old_term + 1))"
  count="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  assert_eq "count_after_failover_8" "8" "$count"

  start_node "$l"
  wait_readyz "${METRICS[$l]}"; assert_ok "old_leader_readyz" "$?"
  wait_log 12 >/dev/null; assert_ok "old_leader_catchup" "$?"
  for i in 0 1 2; do
    lag="$(metric_int "${METRICS[$i]}" raft_apply_lag)"
    [[ "$lag" == "0" ]] || all_lag=0
  done
  assert_eq "all_nodes_apply_lag_0" "1" "$all_lag"
  obs "failover" "new_leader=node$nl term=$new_term count=$count"
  obs "apply_lag" "all_nodes=$all_lag"

  stop_cluster
  sleep 0.2
  assert_eq "no_residual_processes" "0" "$(demo_process_count)"
  return 0
}

main() {
  parse_args "$@"
  setup_colors
  START_MS=$(_now_ms)
  STARTED_AT="$(date -Iseconds)"
  demo_init
  _out "============================================================================"
  _out " SQL 与 Raft 结合专项检查（3 幕）"
  _out "============================================================================"
  preflight || exit 2
  ports_init || exit 2
  SQL_PORTS="$PEERS"
  TOTAL_STEPS=3
  _out "  端口: raft=${PORTS[*]} metrics=${METRICS[*]} peers=$PEERS"

  step_gate && { run_act act1_start || FATAL=1; }
  step_gate && { run_act act2_txn_read || FATAL=1; }
  step_gate && { run_act act3_failover || FATAL=1; }
  finish
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
  main "$@"
  exit $?
fi
