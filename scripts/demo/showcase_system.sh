#!/usr/bin/env bash
# =============================================================================
# scripts/demo/showcase_system.sh — 静态 SQL 基线演示（P0–P4，5 幕，默认关闭动态成员）
#
# 静态 SQL 基线：固定 --peers 的 3 节点启动 → SQL 写 → kill/重启追平 → 快照 + PITR →
# 探针/FENCE 负例（5 幕、84 断言；不启用 --membership，静态行为不变）。
# 动态成员变更 SQL 演示（learner join/promote/remove/replace+retired）见：
#   scripts/demo/showcase_membership.sh（6 幕）
# 一条命令演完 5 件事，每一步都打印 动作 / 观察 / 断言 / 结论：
#   幕 1 启动 3 节点（3 进程、独立 WAL/快照/硬状态，自动选主）
#   幕 2 SQL 写入（CREATE + INSERT 0..9，COUNT/SUM，commit==applied、apply_lag=0）
#   幕 3 故障切换（kill -9 follower → 2/3 仍可写 → 重启追平 → kill -9 leader
#               → 自动选主、term 递增 → 重启旧 leader 追平）
#   幕 4 快照 + file:// 归档 + PITR（快照 → 运行期归档 → 快照后写 5 行 → 停机播种
#               WAL → --archive-now → bustub-pitr --target-index → 恢复节点查询）
#   幕 5 /readyz /metrics / FENCE 负例 / 收尾无残留
#
# 只用 bash / curl / python3 与 build-linux/bin 下已有二进制；不编译、不改源码。
# PITR 逻辑复用 scripts/linux/verify_pitr.sh 的已验证实现（见 lib_demo.sh 注释）。
#
# 用法见 --help；退出码：0=全部 PASS，1=断言失败，2=预检/参数错误，3=--deadline 超时。
# 失败/超时/--keep 都会保留现场目录并打印排查命令。
# =============================================================================
set -uo pipefail

# 先 source 共享库（lib 里会给 ROOT/BIN_DIR 等全局量赋默认空值），再设置本脚本路径。
# shellcheck source=./lib_demo.sh
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib_demo.sh"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
BIN_DIR="$BUILD_DIR/bin"
REPLICA="$BIN_DIR/bustub-replica"
SQLCLIENT="$BIN_DIR/bustub-sql-client"
RAFTCTL="$BIN_DIR/raftctl"
PITR="$BIN_DIR/bustub-pitr"

# ── 参数解析 ────────────────────────────────────────────────────────────────
usage() {
  cat <<'EOF'
用法: bash scripts/demo/showcase_system.sh [选项]

静态 SQL 基线演示（P0–P4，5 幕）：固定 --peers 3 节点，默认关闭动态成员；
启动 3 节点 → SQL 写 → kill follower/leader + 重启追平
  → 快照 + file:// 归档 + PITR → /readyz /metrics / FENCE 负例。
每一步打印 动作/观察/断言/结论；失败保留现场。
动态成员变更 SQL 演示见 scripts/demo/showcase_membership.sh（6 幕）。

选项:
  --scenario basic|ha|recovery|all   幕组合（默认 all）
                                     basic=1+2+5  ha=1+2+3+5  recovery=1+2+4+5
  --pace <秒>                        每步停顿（默认 1.0；--ci 强制 0）
  --interactive                      每步回车继续
  --ci                               无颜色；人类输出走 stderr；stdout 只输出一行 JSON
  --keep                             成功也保留现场目录（失败/超时总是保留）
  --no-color                         关闭 ANSI 颜色（NO_COLOR=1 等效）
  --base-port <P>                    固定端口：raft P..P+2 / metrics P+100..P+102 /
                                     恢复节点 P+200..P+201；不传则自动选 8 个空闲端口
  --timeout <秒>                     单步等待超时（默认 15）
  --deadline <秒>                    总时长硬上限（默认 270；超时退出码 3 并保留现场）
  --inject-fail pitr|leader|none     只给验收用：故意让对应幕失败，验证失败保留现场
  --out <dir>                        额外输出 demo.json / summary.md（相对仓库根解析）
                                     例：--out artifacts/demo_5min/run1
  -h, --help                         打印本帮助

退出码: 0=全部 PASS | 1=有断言失败 | 2=预检/参数错误 | 3=--deadline 超时
环境变量: BUILD_DIR（默认 <仓库>/build-linux）；NO_COLOR=1 等效 --no-color

示例:
  bash scripts/demo/showcase_system.sh --ci
  bash scripts/demo/showcase_system.sh --ci --out artifacts/demo_5min/run1
  bash scripts/demo/showcase_system.sh --scenario ha --pace 2 --keep
EOF
}

_need_arg() { # <option> <value>
  if [[ -z "${2:-}" ]]; then
    echo "showcase_system: $1 需要一个参数" >&2
    usage >&2
    exit 2
  fi
}

parse_args() {
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --scenario)
        _need_arg "$1" "${2:-}"
        SCENARIO="$2"
        shift 2
        ;;
      --scenario=*)
        SCENARIO="${1#*=}"
        shift
        ;;
      --pace)
        _need_arg "$1" "${2:-}"
        PACE="$2"
        shift 2
        ;;
      --pace=*)
        PACE="${1#*=}"
        shift
        ;;
      --interactive)
        INTERACTIVE=1
        shift
        ;;
      --ci)
        CI=1
        PACE=0
        CLR_OFF=1
        shift
        ;;
      --keep)
        KEEP=1
        shift
        ;;
      --no-color)
        CLR_OFF=1
        shift
        ;;
      --base-port)
        _need_arg "$1" "${2:-}"
        BASE_PORT="$2"
        shift 2
        ;;
      --base-port=*)
        BASE_PORT="${1#*=}"
        shift
        ;;
      --timeout)
        _need_arg "$1" "${2:-}"
        STEP_TIMEOUT="$2"
        shift 2
        ;;
      --timeout=*)
        STEP_TIMEOUT="${1#*=}"
        shift
        ;;
      --deadline)
        _need_arg "$1" "${2:-}"
        DEADLINE_S="$2"
        shift 2
        ;;
      --deadline=*)
        DEADLINE_S="${1#*=}"
        shift
        ;;
      --inject-fail)
        _need_arg "$1" "${2:-}"
        INJECT_FAIL="$2"
        shift 2
        ;;
      --inject-fail=*)
        INJECT_FAIL="${1#*=}"
        shift
        ;;
      --out)
        _need_arg "$1" "${2:-}"
        OUT_DIR="$2"
        shift 2
        ;;
      --out=*)
        OUT_DIR="${1#*=}"
        shift
        ;;
      -h | --help)
        usage
        exit 0
        ;;
      *)
        echo "showcase_system: 未知参数: $1" >&2
        usage >&2
        exit 2
        ;;
    esac
  done

  case "$SCENARIO" in
    basic | ha | recovery | all) ;;
    *)
      echo "showcase_system: --scenario 只接受 basic|ha|recovery|all（收到 $SCENARIO）" >&2
      exit 2
      ;;
  esac
  case "$INJECT_FAIL" in
    none | pitr | leader) ;;
    *)
      echo "showcase_system: --inject-fail 只接受 none|pitr|leader（收到 $INJECT_FAIL）" >&2
      exit 2
      ;;
  esac
  if ! [[ "$BASE_PORT" =~ ^[0-9]+$ && "$STEP_TIMEOUT" =~ ^[0-9]+$ && "$DEADLINE_S" =~ ^[0-9]+$ ]]; then
    echo "showcase_system: --base-port/--timeout/--deadline 必须是整数" >&2
    exit 2
  fi
  if [[ "$OUT_DIR" != /* && -n "$OUT_DIR" ]]; then
    OUT_DIR="$ROOT/$OUT_DIR"
  fi
  return 0
}

scenario_has() { # <3|4>
  case "$1" in
    3) [[ "$SCENARIO" == "ha" || "$SCENARIO" == "all" ]] ;;
    4) [[ "$SCENARIO" == "recovery" || "$SCENARIO" == "all" ]] ;;
    *) return 1 ;;
  esac
}

step_gate() {
  if [[ "$FATAL" -ne 0 || "$TIMEOUT_FLAG" -ne 0 ]]; then return 1; fi
  deadline_check
}

run_act() { # <function>：调用一幕，保证 step_end 一定被记录
  local fn="$1" rc
  "$fn"
  rc=$?
  if [[ "$STEP_OPEN" -eq 1 ]]; then step_end; fi
  return "$rc"
}

# ── 幕 1：启动 3 节点 ───────────────────────────────────────────────────────
act1_start_cluster() {
  step_begin 1 start_cluster "启动 3 节点"
  act "启动 3 个独立 bustub-replica 进程（raft=${PORTS[*]} metrics=${METRICS[*]}，peers 固定）"
  local i ready=0
  for i in 0 1 2; do start_node "$i"; done
  obs "node_pids" "node0=${NODE_PID[0]} node1=${NODE_PID[1]} node2=${NODE_PID[2]}"

  for i in 0 1 2; do
    if wait_readyz "${METRICS[$i]}"; then
      http_get "http://127.0.0.1:${METRICS[$i]}/readyz"
      ready=$((ready + 1))
      obs "node${i}_readyz" "${HTTP_BODY} (HTTP ${HTTP_CODE})"
    else
      obs "node${i}_readyz" "timeout"
      _out "  node$i 日志尾部:"
      tail -15 "$DEMO_DIR/node$i/node.log" >&2 || true
    fi
  done
  assert_eq "readyz_3_of_3" "3" "$ready"
  if [[ "$ready" -ne 3 ]]; then fatal "3 节点未全部 /readyz=ready"; return 1; fi

  local lp="" l rc commit="" _
  lp="$(wait_leader)"
  rc=$?
  assert_ok "leader_elected" "$rc"
  if [[ "$rc" -ne 0 || -z "$lp" ]]; then fatal "15s 内没有选出 leader"; return 1; fi
  assert_match "leader_port_in_cluster" "^(${PORTS[0]}|${PORTS[1]}|${PORTS[2]})$" "$lp"
  l="$(leader_idx "$lp")" || l=""
  if [[ -z "$l" ]]; then fatal "leader 端口 $lp 不属于集群"; return 1; fi

  for _ in $(seq 1 100); do
    commit="$(metric_int "${METRICS[$l]}" raft_commit_index)"
    if [[ "$commit" =~ ^[0-9]+$ && "$commit" -ge 1 ]]; then break; fi
    sleep 0.1
  done
  assert_ge "leader_commit_index_ge_1" "${commit:-0}" 1

  local status role2 role0 term alive _try
  for _try in $(seq 1 30); do
    status="$(raftctl --status 2>/dev/null)"
    role2="$(grep -c 'role=2' <<<"$status" || true)"
    role0="$(grep -c 'role=0' <<<"$status" || true)"
    if [[ "$role2" == "1" && "$role0" == "2" ]]; then break; fi
    sleep 0.1
  done
  assert_eq "single_leader" "1" "$role2"
  assert_eq "followers_2" "2" "$role0"
  _out "  观察: raftctl --status"
  while IFS= read -r line; do
    [[ -n "$line" ]] && _out "    $line"
  done <<<"$status"
  alive="$(alive_nodes_count)"
  assert_eq "processes_3_alive" "3" "$alive"
  term="$(status_leader_term)"
  obs "leader" "node$l term=${term:-?} commit=${commit:-?}"
  return 0
}

# ── 幕 2：SQL 写入 ──────────────────────────────────────────────────────────
act2_sql_write() {
  step_begin 2 sql_write "SQL 写入"
  act "CREATE TABLE demo(v int) + INSERT 0..9，查询 COUNT/SUM，等 3 节点日志 >= 12"
  local out rc ok_inserts=0 count sum i l log_out commit applied lag
  out="$(sql_all 'CREATE TABLE demo(v int);')"
  rc=$?
  assert_ok "create_table_rc" "$rc"
  assert_contains "create_table_ok" "$out" "OK"
  if [[ "$rc" -ne 0 ]]; then fatal "CREATE TABLE 失败"; return 1; fi

  for i in $(seq 0 9); do
    if sql_all "INSERT INTO demo VALUES ($i);" >/dev/null 2>&1; then
      ok_inserts=$((ok_inserts + 1))
    fi
  done
  assert_eq "inserts_10_ok" "10" "$ok_inserts"

  count="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  sum="$(sql_scalar_retry 'SELECT SUM(v) FROM demo;')"
  assert_eq "count_10" "10" "$count"
  assert_eq "sum_45" "45" "$sum"
  if [[ "$count" != "10" || "$sum" != "45" ]]; then
    fatal "写入结果不符合预期（COUNT=$count SUM=$sum）"
    return 1
  fi

  log_out="$(wait_log 12)"
  rc=$?
  assert_ok "all_nodes_log_ge_12" "$rc"
  obs "rows" "COUNT(*)=$count SUM(v)=$sum"
  obs "wait_log" "${log_out:-timeout}"

  l="$(leader_idx "$(leader_port 2>/dev/null || true)")" || l=""
  if [[ -z "$l" ]]; then fatal "读不到 leader"; return 1; fi
  local _try
  for _try in $(seq 1 20); do
    commit="$(metric_int "${METRICS[$l]}" raft_commit_index)"
    applied="$(metric_int "${METRICS[$l]}" raft_last_applied)"
    lag="$(metric_int "${METRICS[$l]}" raft_apply_lag)"
    if [[ "$commit" == "$applied" && "$lag" == "0" ]]; then break; fi
    sleep 0.1
  done
  assert_eq "commit_eq_applied" "$commit" "$applied"
  assert_eq "apply_lag_0" "0" "$lag"
  obs "leader_metrics" "commit=$commit applied=$applied apply_lag=$lag"
  return 0
}

# ── 幕 3：kill follower / kill leader / 重启追平 ─────────────────────────────
act3_failover() {
  step_begin 3 failover "故障切换：kill follower / leader / 重启追平"
  act "kill -9 follower → 2/3 继续写 → 重启追平 → kill -9 leader → 自动选主 → 重启旧 leader 追平"
  local lp l f old_term status alive ok_inserts=0 count i log_out rc
  old_term="$(status_max_term)"
  lp="$(leader_port 2>/dev/null || true)"
  l="$(leader_idx "$lp")" || l=""
  if [[ -z "$l" || -z "$old_term" ]]; then fatal "读不到 leader/term"; return 1; fi
  f=$(((l + 1) % 3))
  obs "leader_before" "node$l follower=node$f term=$old_term"

  # (一) kill follower，继续写 5 行
  kill_node9 "$f"
  sleep 0.2
  alive="$(alive_nodes_count)"
  assert_eq "alive_after_follower_kill" "2" "$alive"
  for i in $(seq 10 14); do
    if sql_all "INSERT INTO demo VALUES ($i);" >/dev/null 2>&1; then
      ok_inserts=$((ok_inserts + 1))
    fi
  done
  assert_eq "quorum_writes_5_ok" "5" "$ok_inserts"
  count="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  assert_eq "count_15_with_2_of_3" "15" "$count"
  if [[ "$count" != "15" ]]; then fatal "2/3 多数派下写入后 COUNT=$count != 15"; return 1; fi

  # (二) 重启 follower，等追平
  start_node "$f"
  if wait_readyz "${METRICS[$f]}"; then
    http_get "http://127.0.0.1:${METRICS[$f]}/readyz"
    obs "follower_restart_readyz" "${HTTP_BODY} (HTTP ${HTTP_CODE})"
    assert_eq "follower_restart_readyz" "ready" "$HTTP_BODY"
  else
    obs "follower_restart_readyz" "timeout"
    assert_eq "follower_restart_readyz" "ready" "timeout"
    fatal "重启 follower 后 /readyz 未 ready"
    return 1
  fi
  log_out="$(wait_log 17)"
  rc=$?
  assert_ok "follower_catchup_log_ge_17" "$rc"
  obs "follower_catchup" "${log_out:-timeout}"
  if [[ "$rc" -ne 0 ]]; then fatal "follower 未追平到 log>=17"; return 1; fi
  # 等三节点 apply_lag 归零，避免“刚追平日志就杀 leader”时新 leader 还没 apply。
  local _i _try _lag _all_applied=1
  for _i in 0 1 2; do
    for _try in $(seq 1 100); do
      _lag="$(metric_int "${METRICS[$_i]}" raft_apply_lag)"
      [[ "$_lag" == "0" ]] && break
      sleep 0.05
    done
    [[ "$_lag" == "0" ]] || _all_applied=0
  done
  assert_eq "all_nodes_apply_lag_0_before_leader_kill" "1" "$_all_applied"

  # (三) kill leader，等新 leader
  local t0 t1 failover_ms lp2 nl new_term
  t0=$(_now_ms)
  kill_node9 "$l"
  lp2="$(wait_leader 25)"
  rc=$?
  t1=$(_now_ms)
  failover_ms=$((t1 - t0))
  assert_ok "new_leader_within_5s" "$rc"
  if [[ "$rc" -ne 0 || -z "$lp2" ]]; then fatal "kill leader 后 5s 内没有新 leader"; return 1; fi
  nl="$(leader_idx "$lp2")" || nl=""
  assert_ne "new_leader_differs_from_old" "$l" "$nl"
  new_term="$(status_max_term)"
  assert_ge "term_increased" "${new_term:-0}" "$((old_term + 1))"
  count="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  assert_eq "count_15_after_failover" "15" "$count"
  obs "failover" "new_leader=node$nl term=$new_term failover=${failover_ms}ms"

  # (四) 重启旧 leader，等追平
  start_node "$l"
  if wait_readyz "${METRICS[$l]}"; then
    http_get "http://127.0.0.1:${METRICS[$l]}/readyz"
    obs "old_leader_restart_readyz" "${HTTP_BODY} (HTTP ${HTTP_CODE})"
    assert_eq "old_leader_restart_readyz" "ready" "$HTTP_BODY"
  else
    obs "old_leader_restart_readyz" "timeout"
    assert_eq "old_leader_restart_readyz" "ready" "timeout"
    fatal "重启旧 leader 后 /readyz 未 ready"
    return 1
  fi
  log_out="$(wait_log 18)"
  rc=$?
  assert_ok "old_leader_catchup_log_ge_18" "$rc"
  obs "old_leader_catchup" "${log_out:-timeout}"
  if [[ "$rc" -ne 0 ]]; then fatal "旧 leader 未追平到 log>=18"; return 1; fi

  alive="$(alive_nodes_count)"
  assert_eq "processes_3_alive_after_recovery" "3" "$alive"
  status="$(raftctl --status 2>/dev/null)"
  _out "  观察: raftctl --status（追平后）"
  while IFS= read -r line; do
    [[ -n "$line" ]] && _out "    $line"
  done <<<"$status"
  obs "status_after" "$(printf '%s' "$status" | tr '\n' ';')"

  local dur
  dur=$(( $(_now_ms) - STEP_T0_MS ))
  assert_le "act_duration_le_5s" "$dur" 5000
  obs "act_duration" "${dur}ms"

  if [[ "$INJECT_FAIL" == "leader" ]]; then
    _out "  ${C_YELLOW}注入故障${C_RESET}: --inject-fail leader（故意让断言失败，验证失败保留现场）"
    assert_eq "injected_fail_leader" "$l" "$nl"
  fi
  return 0
}

# ── 幕 4：快照 + file:// 归档 + PITR ────────────────────────────────────────
act4_snapshot_pitr() {
  local sid="${1:-4}"
  step_begin "$sid" snapshot_pitr "快照 / file:// 归档 / PITR"
  act "leader 快照 → 等 ArchiveCoordinator 上传 file:// → 快照后写 5 行 → 停机播种 WAL → --archive-now → PITR --target-index → 启动恢复节点"
  local cur count_before sum_before snap_dir snap_bytes i
  cur="$(leader_idx "$(leader_port 2>/dev/null || true)")" || cur=""
  if [[ -z "$cur" ]]; then fatal "读不到当前 leader"; return 1; fi
  count_before="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  sum_before="$(sql_scalar_retry 'SELECT SUM(v) FROM demo;')"
  if [[ ! "$count_before" =~ ^[0-9]+$ || ! "$sum_before" =~ ^[0-9]+$ ]]; then
    fatal "快照前查询失败（COUNT=$count_before SUM=$sum_before）"
    return 1
  fi
  obs "before_snapshot" "COUNT=$count_before SUM=$sum_before leader=node$cur"

  # 1) 触发快照（来源 verify_pitr.sh:304-320）
  take_snapshot
  assert_ok "snapshot_rc" "$SNAP_RC"
  assert_match "snapshot_output" "snapshot index=[0-9]+" "$SNAP_OUT"
  assert_ge "snapshot_index_positive" "${SNAP_INDEX:-0}" 1
  if [[ "$SNAP_RC" -ne 0 || ! "${SNAP_INDEX:-}" =~ ^[0-9]+$ || "${SNAP_INDEX:-0}" -lt 1 ]]; then
    fatal "快照失败: $SNAP_OUT"
    return 1
  fi
  SNAP_LEADER="$cur"
  snap_dir="$DEMO_DIR/node$cur/snap/snap-$SNAP_INDEX"
  SNAP_TERM="$(meta_field "$snap_dir/MANIFEST" last_term)"
  snap_bytes="$(meta_field "$snap_dir/MANIFEST" state_bytes)"
  assert_file "snapshot_manifest_exists" "$snap_dir/MANIFEST"
  assert_file "snapshot_state_exists" "$snap_dir/state.bin"
  assert_eq "snapshot_manifest_last_index" "$SNAP_INDEX" "$(meta_field "$snap_dir/MANIFEST" last_index)"
  obs "snapshot" "index=$SNAP_INDEX term=${SNAP_TERM:-?} bytes=${snap_bytes:-?}"
  if [[ -z "$SNAP_TERM" || -z "$snap_bytes" ]]; then
    fatal "MANIFEST 缺 last_term/state_bytes"
    return 1
  fi

  # 2) 等运行期自动归档（来源 verify_pitr.sh:334-371）
  if wait_snapshot_archived "$SNAP_INDEX" 8; then
    assert_ok "snapshot_archived_within_8s" 0
  else
    assert_ok "snapshot_archived_within_8s" 1
  fi
  if verify_archive_meta "$SNAP_INDEX" >"$DEMO_DIR/archive_meta_check.txt" 2>&1; then
    assert_ok "archive_meta_consistent" 0
    obs "archive_meta" "$(cat "$DEMO_DIR/archive_meta_check.txt")"
  else
    assert_ok "archive_meta_consistent" 1
    tail -5 "$DEMO_DIR/archive_meta_check.txt" >&2 || true
  fi

  # 3) 快照后写 5 行（给 PITR 留“可回滚的尾巴”）
  local post_start="$count_before" post_ok=0
  for i in $(seq "$post_start" $((post_start + 4))); do
    if sql_all "INSERT INTO demo VALUES ($i);" >/dev/null 2>&1; then
      post_ok=$((post_ok + 1))
    fi
  done
  assert_eq "post_snapshot_inserts_5_ok" "5" "$post_ok"
  local count_after sum_after
  count_after="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  sum_after="$(sql_scalar_retry 'SELECT SUM(v) FROM demo;')"
  assert_eq "count_after_post_writes" "$((count_before + 5))" "$count_after"
  assert_eq "sum_after_post_writes" "$((sum_before + 5 * post_start + 10))" "$sum_after"
  obs "after_post_writes" "COUNT=$count_after SUM=$sum_after"

  # 4) 停机前采集指标（幕 5 回放用，来源方案 §3.4.4）
  for i in 0 1 2; do metrics_dump "$i" || true; done

  # 5) 停机（优雅优先，再兜底 KILL）
  stop_cluster
  sleep 0.2
  local proc_count
  proc_count="$(demo_process_count)"
  assert_eq "cluster_stopped_no_process" "0" "$proc_count"

  # 6) WAL 归档：GC 语义播种真实段 + timeline → 生产同源 --archive-now
  local leader_dir="$DEMO_DIR/node$cur"
  if seed_wal_archive "$leader_dir"; then
    assert_ok "wal_segments_seeded" 0
  else
    assert_ok "wal_segments_seeded" 1
  fi
  obs "wal_seed" "segments=$SEEDED_SEGMENTS"
  if archive_now "$leader_dir"; then
    assert_ok "archive_now_rc0" 0
  else
    assert_ok "archive_now_rc0" 1
    tail -10 "$DEMO_DIR/archive_now.log" >&2 || true
  fi
  assert_file "object_wal_manifest" "$STORE_DIR/$PREFIX/wal/wal_archive.manifest"
  assert_file "object_wal_timeline" "$STORE_DIR/$PREFIX/wal/wal_timeline.jsonl"
  local wal_segments wal_last
  wal_segments="$(find "$STORE_DIR/$PREFIX/wal" -maxdepth 1 -name 'wal-*.log' 2>/dev/null | wc -l | tr -d ' ')"
  assert_ge "object_wal_segments_ge_1" "${wal_segments:-0}" 1
  wal_last="$(meta_field "$STORE_DIR/$PREFIX/wal/wal_archive.manifest" last_index)"
  assert_ge "wal_manifest_last_index_gt_snapshot" "${wal_last:-0}" "$((SNAP_INDEX + 1))"
  obs "objects_wal" "segments=$wal_segments last_index=${wal_last:-?}"

  # 7) PITR --target-index（来源 verify_pitr.sh:703-724）
  local target=$((SNAP_INDEX + 3))
  if [[ "$INJECT_FAIL" == "pitr" ]]; then
    _out "  ${C_YELLOW}注入故障${C_RESET}: --inject-fail pitr（target 改成快照点，bustub-pitr 会以退出码 4 拒绝）"
    target="$SNAP_INDEX"
  fi
  pitr_restore "$target" "$DEMO_DIR/restore"
  assert_ok "pitr_restore_rc0" "$PITR_RC"
  obs "pitr" "target=$target rc=$PITR_RC"
  if [[ "$PITR_RC" -ne 0 ]]; then
    _out "  pitr 日志尾部:"
    tail -10 "$DEMO_DIR/pitr.log" >&2 || true
    fatal "bustub-pitr 恢复失败（退出码 $PITR_RC，见 $DEMO_DIR/pitr.log）"
    return 1
  fi
  local info="$DEMO_DIR/restore/PITR_INFO" hst_meta
  assert_eq "pitr_info_snapshot_index" "$SNAP_INDEX" "$(meta_field "$info" snapshot_index)"
  assert_eq "pitr_info_target_index" "$target" "$(meta_field "$info" target_index)"
  assert_eq "pitr_info_last_wal_index" "$target" "$(meta_field "$info" last_wal_index)"
  assert_eq "pitr_info_records_replayed" "3" "$(meta_field "$info" records_replayed)"
  assert_eq "pitr_info_restore_mode" "snapshot+truncated_wal" "$(meta_field "$info" restore_mode)"
  hst_meta="$(meta_field "$info" hard_state_term)"
  assert_ge "pitr_hard_state_term_floor" "${hst_meta:-0}" "$SNAP_TERM"
  assert_eq "pitr_voted_for_minus_one" "-1" "$(meta_field "$info" voted_for)"
  check_restore_hst "$DEMO_DIR/restore" "$SNAP_TERM"
  obs "pitr_info" "snapshot=$SNAP_INDEX target=$target records_replayed=3 hard_state_term=${hst_meta:-?}"

  # 8) 启动恢复节点并查询（SQL 状态机必须用 bustub-replica）
  start_extra_node "$DEMO_DIR/restore" restore 15000
  if wait_extra_ready; then
    http_get "http://127.0.0.1:$EXTRA_MPORT/readyz"
    obs "restored_readyz" "${HTTP_BODY} (HTTP ${HTTP_CODE})"
    assert_eq "restored_readyz" "ready" "$HTTP_BODY"
  else
    obs "restored_readyz" "timeout"
    assert_eq "restored_readyz" "ready" "timeout"
    _out "  恢复节点日志尾部:"
    tail -15 "$DEMO_DIR/restore.node.log" >&2 || true
    fatal "恢复节点 /readyz 未 ready"
    return 1
  fi
  local fence_hit=0
  if grep -qE 'recovery_fence|term_fence' "$DEMO_DIR/restore.node.log" 2>/dev/null; then fence_hit=1; fi
  assert_eq "restored_no_fence_log" "0" "$fence_hit"

  local rterm exp_count exp_sum exp_rows rcount rsum rrows
  rterm="$(metric_int "$EXTRA_MPORT" raft_term)"
  assert_ge "restored_raft_term_floor" "${rterm:-0}" "${hst_meta:-0}"
  exp_count=$((count_before + 3))
  exp_sum=$((sum_before + post_start + (post_start + 1) + (post_start + 2)))
  exp_rows="$(seq 0 $((exp_count - 1)) | paste -sd, -)"
  SQL_PORTS="$EXTRA_PORT"
  rcount="$(sql_scalar_retry 'SELECT COUNT(*) FROM demo;')"
  rsum="$(sql_scalar_retry 'SELECT SUM(v) FROM demo;')"
  rrows="$(sql_rows_retry demo)"
  SQL_PORTS="$PEERS"
  assert_eq "restored_count_${exp_count}" "$exp_count" "$rcount"
  assert_eq "restored_sum_${exp_sum}" "$exp_sum" "$rsum"
  assert_eq "restored_rows_exact" "$exp_rows" "$rrows"
  obs "restored" "COUNT=$rcount SUM=$rsum rows=$rrows"

  local dur
  dur=$(( $(_now_ms) - STEP_T0_MS ))
  assert_le "act_duration_le_30s" "$dur" 30000
  obs "act_duration" "${dur}ms"
  return 0
}

# ── 幕 5：/readyz / /metrics / FENCE 负例 / 边界 ────────────────────────────
act5_metrics_boundary() {
  local sid="${1:-5}"
  step_begin "$sid" metrics_boundary "readyz / metrics / 边界"
  act "恢复节点 /readyz+/healthz → 四组指标断言 → FENCE 负例（删 HST1 必须拒绝启动）→ 收尾无残留"
  local i

  # 1) 恢复节点 /readyz 四态语义 + /healthz
  if [[ -n "$EXTRA_PID" ]] && kill -0 "$EXTRA_PID" 2>/dev/null && [[ "$EXTRA_TAG" == "restore" ]]; then
    http_get "http://127.0.0.1:$EXTRA_MPORT/readyz"
    assert_eq "restored_readyz_200" "200" "$HTTP_CODE"
    assert_eq "restored_readyz_body" "ready" "$HTTP_BODY"
    http_get "http://127.0.0.1:$EXTRA_MPORT/healthz"
    assert_eq "restored_healthz_200" "200" "$HTTP_CODE"
    assert_eq "restored_healthz_body" "ok" "$HTTP_BODY"
    local rsnap rlag
    rsnap="$(metric_int "$EXTRA_MPORT" raft_snapshot_index)"
    rlag="$(metric_int "$EXTRA_MPORT" raft_apply_lag)"
    assert_eq "restored_snapshot_index" "${SNAP_INDEX:-}" "$rsnap"
    assert_eq "restored_apply_lag_0" "0" "$rlag"
    obs "restored_readyz" "readyz=ready /healthz=ok (HTTP 200) raft_snapshot_index=$rsnap"
  fi

  # 2) 四组指标：共识 / 复制 / WAL / 归档
  if [[ -n "$SNAP_INDEX" && -f "$DEMO_DIR/metrics-node0.txt" ]]; then
    local lag persist propose afail all_lag=1 all_persist=1 all_propose=1 all_afail=1
    for i in 0 1 2; do
      lag="$(metric_int_from_dump "$i" raft_apply_lag)"
      persist="$(metric_int_from_dump "$i" raft_persist_errors)"
      propose="$(metric_int_from_dump "$i" raft_propose_failures_total)"
      afail="$(metric_int_from_dump "$i" archive_failures_total)"
      _out "  观察: node$i apply_lag=${lag:-?} persist_errors=${persist:-?} propose_failures=${propose:-?} archive_failures=${afail:-?}"
      [[ "$lag" == "0" ]] || all_lag=0
      [[ "$persist" == "0" ]] || all_persist=0
      [[ "$propose" == "0" ]] || all_propose=0
      [[ "$afail" == "0" ]] || all_afail=0
    done
    assert_eq "all_nodes_apply_lag_0" "1" "$all_lag"
    assert_eq "all_nodes_persist_errors_0" "1" "$all_persist"
    assert_eq "all_nodes_propose_failures_0" "1" "$all_propose"
    assert_eq "all_nodes_archive_failures_0" "1" "$all_afail"
    local leader_absnap leader_alag leader_rsnap lag_ok=0
    leader_absnap="$(metric_int_from_dump "${SNAP_LEADER:-0}" archive_last_snapshot_index)"
    leader_alag="$(metric_int_from_dump "${SNAP_LEADER:-0}" archive_lag_seconds)"
    leader_rsnap="$(metric_int_from_dump "${SNAP_LEADER:-0}" raft_snapshot_index)"
    assert_eq "leader_archive_last_snapshot_index" "$SNAP_INDEX" "$leader_absnap"
    if [[ "$leader_alag" =~ ^[0-9]+$ && "$leader_alag" -lt 10 ]]; then lag_ok=1; fi
    assert_eq "leader_archive_lag_seconds_lt_10" "1" "$lag_ok"
    assert_eq "leader_raft_snapshot_index" "$SNAP_INDEX" "$leader_rsnap"
    obs "archive" "last_snapshot_index=$leader_absnap lag_seconds=${leader_alag:-?} failures=0"
  else
    # basic/ha：集群仍在运行，直接读活指标
    for i in 0 1 2; do
      if node_alive "$i"; then
        local lag persist propose
        lag="$(metric_int "${METRICS[$i]}" raft_apply_lag)"
        persist="$(metric_int "${METRICS[$i]}" raft_persist_errors)"
        propose="$(metric_int "${METRICS[$i]}" raft_propose_failures_total)"
        assert_eq "node${i}_apply_lag_0" "0" "$lag"
        assert_eq "node${i}_persist_errors_0" "0" "$persist"
        assert_eq "node${i}_propose_failures_0" "0" "$propose"
        obs "node${i}_metrics" "apply_lag=$lag persist_errors=$persist propose_failures=$propose"
      fi
    done
  fi

  # 3) FENCE 负例：删除 HST1 后必须拒绝启动（严格 FENCE，不是带病启动）
  if [[ -n "$SNAP_INDEX" && -n "${SNAP_LEADER:-}" && -d "$DEMO_DIR/restore" ]]; then
    if [[ -n "$EXTRA_PID" ]]; then
      stop_pid "$EXTRA_PID"
      EXTRA_PID=""
    fi
    fence_negative_case "$DEMO_DIR/restore" missing_hst
    assert_ne "fence_rejected_rc_nonzero" "0" "${FENCE_RC:-0}"
    assert_eq "fence_never_readyz_200" "0" "${FENCE_READYZ:-0}"
    local fence_log_hit=0
    if grep -qE 'term_fence|hard_state_fence' "$FENCE_LOG" 2>/dev/null; then fence_log_hit=1; fi
    assert_eq "fence_log_term_fence" "1" "$fence_log_hit"
    obs "fence" "rc=${FENCE_RC} readyz_ever=${FENCE_READYZ} log=$(basename "${FENCE_LOG:-none}")"
    _out "  观察: $(grep -oE 'term_fence[^ ]*|hard_state_fence' "$FENCE_LOG" 2>/dev/null | head -1)"
  fi

  # 4) 收尾：所有进程停止 + 无残留进程/端口
  stop_cluster
  if [[ -n "$EXTRA_PID" ]]; then
    stop_pid "$EXTRA_PID"
    EXTRA_PID=""
  fi
  sleep 0.2
  local proc_count listen_count
  proc_count="$(demo_process_count)"
  listen_count="$(demo_listening_port_count)"
  assert_eq "no_residual_processes" "0" "${proc_count:-1}"
  assert_eq "no_residual_listening_ports" "0" "${listen_count:-1}"
  obs "residual" "processes=${proc_count:-?} listening_ports=${listen_count:-?}"
  return 0
}

# ── 收尾：证据表 + 摘要 + JSON + 退出码 ─────────────────────────────────────
finish() {
  local elapsed
  elapsed=$(( $(_now_ms) - START_MS ))
  local exit_code=0
  if [[ "$TIMEOUT_FLAG" -eq 1 ]]; then
    exit_code=3
  elif [[ "$FAILS" -gt 0 ]]; then
    exit_code=1
  fi
  EXIT_CODE="$exit_code"
  if [[ "$KEEP" -eq 1 || "$FAILS" -gt 0 || "$TIMEOUT_FLAG" -eq 1 ]]; then SCENE_KEPT=1; fi

  _out ""
  if [[ "$TIMEOUT_FLAG" -eq 1 ]]; then
    _out "${C_YELLOW}--deadline ${DEADLINE_S}s 超时：已停止后续幕，以下为已完成步骤${C_RESET}"
  fi
  print_step_table
  _out ""
  _out "============================================================================"
  local dur_s
  dur_s="$(awk -v ms="$elapsed" 'BEGIN{printf "%.2f", ms/1000}')"
  if [[ "$exit_code" -eq 0 ]]; then
    _out " ${C_GREEN}RESULT: PASS${C_RESET}  duration=${dur_s}s  断言 ${ASSERT_PASS}/${ASSERT_TOTAL}  DEMO_DIR=$DEMO_DIR"
  elif [[ "$TIMEOUT_FLAG" -eq 1 ]]; then
    _out " ${C_YELLOW}RESULT: TIMEOUT${C_RESET}  duration=${dur_s}s  断言 ${ASSERT_PASS}/${ASSERT_TOTAL}  DEMO_DIR=$DEMO_DIR"
    _out " 已完成步骤见上表；现场保留，排查: tail -20 $DEMO_DIR/node*/node.log"
  else
    _out " ${C_RED}RESULT: FAIL${C_RESET}  duration=${dur_s}s  失败 ${FAILS} 项断言（${ASSERT_PASS}/${ASSERT_TOTAL} 通过）  DEMO_DIR=$DEMO_DIR"
    _out " 现场保留，排查: tail -20 $DEMO_DIR/node*/node.log; cat $DEMO_DIR/demo.json"
  fi
  if [[ "$SCENE_KEPT" -eq 1 ]]; then
    _out " 现场: $DEMO_DIR (kept)"
  else
    _out " 现场: $DEMO_DIR (cleanup: 成功默认清理，--keep 可保留)"
  fi
  _out "============================================================================"

  emit_report "$exit_code"

  if [[ "$OUT_DIR" != "" ]]; then
    _out " 产物: $OUT_DIR/{demo.json,summary.md}"
  fi
  return "$exit_code"
}

# ── main ────────────────────────────────────────────────────────────────────
main() {
  parse_args "$@"
  setup_colors
  START_MS=$(_now_ms)
  STARTED_AT="$(date -Iseconds)"
  demo_init
  _out "============================================================================"
  _out " BusTub + Raft 复制系统 · 静态 SQL 基线（P0–P4，5 幕，默认关闭动态成员）"
  _out " 能写 / 能切换 / 能恢复 / 能 PITR / 有指标；固定 --peers，不启用 --membership"
  _out "============================================================================"
  _out "  scenario=$SCENARIO  keep=$KEEP  ci=$CI  deadline=${DEADLINE_S}s  pace=${PACE}s"

  local pre prc
  preflight
  pre=$?
  if [[ "$pre" -ne 0 ]]; then
    _out "preflight: FAIL（退出码 2，未启动任何进程）"
    exit 2
  fi
  ports_init
  prc=$?
  if [[ "$prc" -ne 0 ]]; then
    _out "ports_init: FAIL（退出码 2，未启动任何进程）"
    exit 2
  fi
  SQL_PORTS="$PEERS"
  _out "  端口: raft=${PORTS[*]} metrics=${METRICS[*]} peers=$PEERS"

  step_gate && { run_act act1_start_cluster || FATAL=1; }
  step_gate && { run_act act2_sql_write || FATAL=1; }
  if scenario_has 3; then
    step_gate && { run_act act3_failover || FATAL=1; }
  fi
  if scenario_has 4; then
    step_gate && { run_act act4_snapshot_pitr || FATAL=1; }
  fi
  step_gate && { run_act act5_metrics_boundary || FATAL=1; }

  _out " 说明: 本演示是静态 SQL 基线（固定 --peers、默认关闭动态成员）；动态成员演示: bash scripts/demo/showcase_membership.sh"

  finish
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
  main "$@"
  exit $?
fi
