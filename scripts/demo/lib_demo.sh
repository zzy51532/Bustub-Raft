#!/usr/bin/env bash
# =============================================================================
# scripts/demo/lib_demo.sh — BusTub + Raft 5 分钟演示共享库
#
# 只被 scripts/demo/showcase_system.sh `source`，不单独执行。
# 依赖：bash / curl / python3，以及 build-linux/bin 下已有的四个二进制
#       （bustub-replica、bustub-sql-client、raftctl、bustub-pitr）。
#
# 设计依据：docs/整合/_drafts/48a_demo_5min.md（5 分钟演示方案）。
# 关键取舍：
#   * 不用 set -e：失败要打印现场并继续统计断言，而不是静默退出（方案 §4.6-1）。
#   * PITR 相关函数（快照/归档/PITR/恢复节点/FENCE）从
#     scripts/linux/verify_pitr.sh（P0-6 已验收基线，12s/64 断言）移植，
#     每个函数头标注原脚本行号；不重写 PITR 逻辑（方案 §4.5）。
#   * 端口默认随机空闲（方案 §4.6-10），--base-port 固定时用
#     P/P+1/P+2（raft）与 P+100/P+101/P+102（metrics），恢复节点用 P+200/P+201。
# =============================================================================

# ── 全局状态（由 showcase_system.sh 在 parse_args/demo_init 后填充）───────────
# 可来自环境变量的配置项用 `: "${VAR:=默认}"`，避免 source 时把调用者的环境变量清空。
ROOT=""
: "${BUILD_DIR:=}"
BIN_DIR=""
REPLICA=""
SQLCLIENT=""
RAFTCTL=""
PITR=""

: "${DEMO_DIR:=}"
: "${OUT_DIR:=}"
STORE_DIR=""
STORE_URI=""
PREFIX="demo"

: "${SCENARIO:=all}"
: "${KEEP:=0}"
: "${CI:=0}"
: "${CLR_OFF:=0}"
: "${PACE:=1.0}"
: "${STEP_TIMEOUT:=15}"
: "${DEADLINE_S:=270}"
: "${INJECT_FAIL:=none}"
: "${INTERACTIVE:=0}"
: "${BASE_PORT:=0}"

PORTS=()
METRICS=()
RECOVERY=()
ALL_PORTS=()
PEERS=""
NODE_PID=("" "" "")
PIDS=()

FAILS=0
ASSERT_TOTAL=0
ASSERT_PASS=0
STEP_ASSERT_TOTAL=0
STEP_ASSERT_PASS=0
STEP_FAILS=0
STEP_OK=1
STEP_OPEN=0
CURRENT_STEP=0
TOTAL_STEPS=5
STEP_NAME=""
STEP_TITLE=""
STEP_T0_MS=0
STEP_DURATION_MS=0
STEP_EVIDENCE=""
OBS_KEYS=()
OBS_VALS=()
FATAL=0
TIMEOUT_FLAG=0
SCENE_KEPT=0
START_MS=0
STARTED_AT=""
PLATFORM_OS=""
PLATFORM_KERNEL=""
PLATFORM_ARCH=""
EXIT_CODE=0

# 颜色（默认空串，setup_colors 决定是否填 ANSI）
C_RESET="" C_BOLD="" C_CYAN="" C_GREEN="" C_RED="" C_YELLOW="" C_DIM=""

# ── 时间 / 输出 / 颜色 ──────────────────────────────────────────────────────
_now_ms() { date +%s%3N; }

_out() { # 人类可读输出：CI 模式走 stderr（stdout 只留给 JSON）
  if [[ "$CI" -eq 1 ]]; then
    printf '%s\n' "$*" >&2
  else
    printf '%s\n' "$*"
  fi
}

setup_colors() {
  C_RESET="" C_BOLD="" C_CYAN="" C_GREEN="" C_RED="" C_YELLOW="" C_DIM=""
  [[ "$CI" -eq 1 || "$CLR_OFF" -eq 1 ]] && return 0
  [[ -n "${NO_COLOR:-}" ]] && return 0
  [[ -t 1 ]] || return 0
  C_RESET=$'\033[0m'
  C_BOLD=$'\033[1m'
  C_CYAN=$'\033[36m'
  C_GREEN=$'\033[32m'
  C_RED=$'\033[31m'
  C_YELLOW=$'\033[33m'
  C_DIM=$'\033[2m'
}

_sanitize() { # 单行化：断言/证据列里不允许换行与制表符
  printf '%s' "$1" | tr '\n\t' '  '
}

# ── 断言与步骤记录 ──────────────────────────────────────────────────────────
_record_assert() { # <name> <ok 0|1> <expected> <actual>
  local name="$1" ok="$2" expected actual
  expected="$(_sanitize "$3")"
  actual="$(_sanitize "$4")"
  ASSERT_TOTAL=$((ASSERT_TOTAL + 1))
  STEP_ASSERT_TOTAL=$((STEP_ASSERT_TOTAL + 1))
  if [[ "$ok" -eq 1 ]]; then
    ASSERT_PASS=$((ASSERT_PASS + 1))
    STEP_ASSERT_PASS=$((STEP_ASSERT_PASS + 1))
    _out "  断言: ${C_GREEN}[PASS]${C_RESET} $name"
  else
    FAILS=$((FAILS + 1))
    STEP_FAILS=$((STEP_FAILS + 1))
    STEP_OK=0
    _out "  断言: ${C_RED}[FAIL]${C_RESET} $name"
    _out "         期望: $expected"
    _out "         实际: $actual"
  fi
  if [[ -n "$DEMO_DIR" ]]; then
    printf '%s\t%s\t%s\t%s\t%s\n' "$CURRENT_STEP" "$name" "$ok" "$expected" "$actual" \
      >>"$DEMO_DIR/assertions.tsv"
  fi
}

assert_eq() { # <name> <expected> <actual>
  local ok=0
  [[ "$2" == "$3" ]] && ok=1
  _record_assert "$1" "$ok" "$2" "$3"
  [[ "$ok" -eq 1 ]]
}

assert_ne() { # <name> <unexpected> <actual>
  local ok=0
  [[ "$2" != "$3" ]] && ok=1
  _record_assert "$1" "$ok" "!= $2" "$3"
  [[ "$ok" -eq 1 ]]
}

assert_ge() { # <name> <actual> <floor>：actual >= floor
  local ok=0
  [[ "$2" =~ ^-?[0-9]+$ && "$3" =~ ^-?[0-9]+$ && "$2" -ge "$3" ]] && ok=1
  _record_assert "$1" "$ok" ">= $3" "$2"
  [[ "$ok" -eq 1 ]]
}

assert_le() { # <name> <actual> <ceil>：actual <= ceil
  local ok=0
  [[ "$2" =~ ^-?[0-9]+$ && "$3" =~ ^-?[0-9]+$ && "$2" -le "$3" ]] && ok=1
  _record_assert "$1" "$ok" "<= $3" "$2"
  [[ "$ok" -eq 1 ]]
}

assert_match() { # <name> <ERE> <actual>
  local ok=0
  [[ "$3" =~ $2 ]] && ok=1
  _record_assert "$1" "$ok" "match /$2/" "$3"
  [[ "$ok" -eq 1 ]]
}

assert_contains() { # <name> <haystack> <needle>
  local ok=0
  [[ "$2" == *"$3"* ]] && ok=1
  _record_assert "$1" "$ok" "contains '$3'" "$2"
  [[ "$ok" -eq 1 ]]
}

assert_ok() { # <name> <exit_code>：exit_code == 0
  assert_eq "$1" "0" "$2"
}

assert_file() { # <name> <path>
  local ok=0
  [[ -f "$2" ]] && ok=1
  _record_assert "$1" "$ok" "file exists: $2" "$([[ -e "$2" ]] && echo exists || echo missing)"
  [[ "$ok" -eq 1 ]]
}

fatal() { # <reason>：记录失败并标记本幕不可继续
  _record_assert "fatal_${CURRENT_STEP}" 0 "no fatal" "$1"
  FATAL=1
  _out "  ${C_RED}中止${C_RESET}: $1"
  return 1
}

obs() { # <key> <human_value>：记录观察值（进 JSON observations 与证据表）
  OBS_KEYS+=("$1")
  OBS_VALS+=("$2")
  STEP_EVIDENCE="${STEP_EVIDENCE}${1}=$(_sanitize "$2"); "
  _out "  观察: $(_sanitize "$2")"
}

act() { # <human_text>：打印本幕动作
  _out "  动作: $1"
}

step_begin() { # <id> <en_name> <zh_title>
  CURRENT_STEP="$1"
  STEP_NAME="$2"
  STEP_TITLE="$3"
  STEP_OK=1
  STEP_OPEN=1
  STEP_ASSERT_TOTAL=0
  STEP_ASSERT_PASS=0
  STEP_FAILS=0
  STEP_EVIDENCE=""
  OBS_KEYS=()
  OBS_VALS=()
  STEP_T0_MS=$(_now_ms)
  _out ""
  _out "${C_BOLD}${C_CYAN}[${CURRENT_STEP}/${TOTAL_STEPS}] ${STEP_TITLE}${C_RESET}"
}

step_end() {
  [[ "$STEP_OPEN" -eq 1 ]] || return 0
  STEP_OPEN=0
  STEP_DURATION_MS=$(( $(_now_ms) - STEP_T0_MS ))
  local obs_json="{}" args=() i ok="1"
  if [[ ${#OBS_KEYS[@]} -gt 0 ]]; then
    for i in "${!OBS_KEYS[@]}"; do
      args+=("${OBS_KEYS[$i]}=${OBS_VALS[$i]}")
    done
    obs_json="$(json_obj "${args[@]}")"
  fi
  [[ "$STEP_FAILS" -gt 0 ]] && ok="0"
  printf '%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$CURRENT_STEP" "$STEP_NAME" "$ok" "$STEP_DURATION_MS" "$obs_json" \
    "$(_sanitize "$STEP_EVIDENCE")" >>"$DEMO_DIR/steps.tsv"
  if [[ "$STEP_FAILS" -eq 0 ]]; then
    _out "  结论: ${C_GREEN}PASS${C_RESET} ${STEP_ASSERT_PASS}/${STEP_ASSERT_TOTAL} 断言, 耗时 ${STEP_DURATION_MS}ms"
  else
    _out "  结论: ${C_RED}FAIL${C_RESET} ${STEP_ASSERT_PASS}/${STEP_ASSERT_TOTAL} 断言通过, 失败 ${STEP_FAILS} 项, 耗时 ${STEP_DURATION_MS}ms"
  fi
  # 节奏控制（--ci 时 PACE=0；--interactive 时回车继续）
  if [[ "$CI" -eq 0 ]]; then
    sleep "$PACE" 2>/dev/null || true
  fi
  if [[ "$INTERACTIVE" -eq 1 && -r /dev/tty ]]; then
    read -r -p "  ${C_DIM}按回车继续（Ctrl-C 退出）...${C_RESET}" _ </dev/tty || true
  fi
  return 0
}

deadline_check() {
  local elapsed
  elapsed=$(( $(_now_ms) - START_MS ))
  if [[ "$DEADLINE_S" -gt 0 && "$elapsed" -gt $((DEADLINE_S * 1000)) ]]; then
    TIMEOUT_FLAG=1
    _out "  ${C_YELLOW}超时保护${C_RESET}: 已耗时 ${elapsed}ms > --deadline ${DEADLINE_S}s，跳过剩余幕并保留现场"
    return 1
  fi
  return 0
}

# ── JSON 小工具 ─────────────────────────────────────────────────────────────
json_obj() { # key=value ... -> 单行 JSON 对象
  python3 - "$@" <<'PY'
import json, sys
obj = {}
for arg in sys.argv[1:]:
    key, _, val = arg.partition("=")
    obj[key] = val
print(json.dumps(obj, ensure_ascii=False, sort_keys=True))
PY
}

# ── 端口（来源：scripts/linux/verify_pitr.sh:135-161，改为可选固定端口）──────
pick_ports() { # <n> -> n 个当前空闲的 loopback 端口（空格分隔）
  python3 - "$1" <<'PY'
import socket, sys
n = int(sys.argv[1])
socks = []
try:
    for _ in range(n):
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        socks.append(s)
    print(" ".join(str(s.getsockname()[1]) for s in socks))
finally:
    for s in socks:
        s.close()
PY
}

port_free() { # <port> -> 0 表示可绑定（SO_REUSEADDR：仅剩 TIME_WAIT 的端口不算被占用；活跃 LISTEN 仍会失败）
  python3 - "$1" <<'PY'
import socket, sys
port = int(sys.argv[1])
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
try:
    s.bind(("127.0.0.1", port))
except OSError:
    sys.exit(1)
finally:
    s.close()
PY
}

pick_unique_port() {
  local p="" attempt existing
  for attempt in 1 2 3 4 5 6; do
    p="$(pick_ports 1)"
    [[ -n "$p" ]] || continue
    existing=0
    for e in "${ALL_PORTS[@]:-}"; do
      [[ "$e" == "$p" ]] && existing=1
    done
    [[ "$existing" -eq 0 ]] && { printf '%s' "$p"; return 0; }
  done
  printf '%s' "$p"
}

ports_init() {
  local attempt arr i n
  for attempt in 1 2 3; do
    if [[ "$BASE_PORT" -gt 0 ]]; then
      PORTS=("$BASE_PORT" "$((BASE_PORT + 1))" "$((BASE_PORT + 2))")
      METRICS=("$((BASE_PORT + 100))" "$((BASE_PORT + 101))" "$((BASE_PORT + 102))")
      RECOVERY=("$((BASE_PORT + 200))" "$((BASE_PORT + 201))")
      for i in "${PORTS[@]}" "${METRICS[@]}" "${RECOVERY[@]}"; do
        if ! port_free "$i"; then
          _out "preflight: --base-port ${BASE_PORT} 的端口 $i 已被占用（换一个 base 或去掉 --base-port 用随机端口）"
          return 2
        fi
      done
      break
    fi
    read -r -a arr <<<"$(pick_ports 8)"
    n="$(printf '%s\n' "${arr[@]}" | sort -u | wc -l | tr -d ' ')"
    if [[ "${#arr[@]}" -eq 8 && "$n" -eq 8 ]]; then
      PORTS=("${arr[0]}" "${arr[1]}" "${arr[2]}")
      METRICS=("${arr[3]}" "${arr[4]}" "${arr[5]}")
      RECOVERY=("${arr[6]}" "${arr[7]}")
      break
    fi
  done
  if [[ "${#PORTS[@]}" -ne 3 || "${#METRICS[@]}" -ne 3 ]]; then
    _out "preflight: 取空闲端口失败"
    return 2
  fi
  ALL_PORTS=("${PORTS[@]}" "${METRICS[@]}" "${RECOVERY[@]}")
  PEERS="${PORTS[0]},${PORTS[1]},${PORTS[2]}"
  return 0
}

# ── 预检 ────────────────────────────────────────────────────────────────────
preflight() {
  PLATFORM_OS="$(uname -s)"
  PLATFORM_KERNEL="$(uname -r)"
  PLATFORM_ARCH="$(uname -m)"
  if [[ "$PLATFORM_OS" != "Linux" ]]; then
    _out "preflight: 本 demo 只支持 Linux / WSL2（当前 uname -s=$PLATFORM_OS）。"
    _out "           Windows 原生缺 bustub-pitr 与 POSIX 信号语义，请在 WSL2 Ubuntu 内运行。"
    return 2
  fi
  local tool
  for tool in "$REPLICA" "$SQLCLIENT" "$RAFTCTL" "$PITR"; do
    if [[ ! -x "$tool" ]]; then
      _out "preflight: 缺少可执行文件 $tool"
      _out "           先构建：cmake --build ${BUILD_DIR:-$ROOT/build-linux} -j\"\$(nproc)\" --target bustub-replica bustub-sql-client raftctl bustub-pitr"
      return 2
    fi
  done
  for tool in curl python3 pgrep ss; do
    if ! command -v "$tool" >/dev/null 2>&1; then
      _out "preflight: 缺少运行时依赖 $tool"
      return 2
    fi
  done
  local residual
  residual="$(pgrep -af 'bustub-replica.*bustub-demo' 2>/dev/null | grep -v 'showcase_system.sh' | head -5 || true)"
  if [[ -n "$residual" ]]; then
    _out "preflight: 发现上一场 demo 残留进程，先清理再演示："
    _out "$residual"
    _out "           pkill -9 -f 'bustub-replica.*bustub-demo'"
    return 2
  fi
  return 0
}

# ── 节点进程管理 ────────────────────────────────────────────────────────────
start_node() { # <id>：按固定参数启动/重启节点（同数据目录）
  local i="$1"
  local dir="$DEMO_DIR/node$i"
  mkdir -p "$dir"
  "$REPLICA" --id "$i" --port "${PORTS[$i]}" --peers "$PEERS" \
    --metrics-port "${METRICS[$i]}" \
    --db "$dir/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hs.bin" --pid-file "$dir/pid" \
    --archive-dir "$dir/wal-archive" \
    --object-store-uri "$STORE_URI" --archive-prefix "$PREFIX" \
    --wait-ms 15000 --serve >"$dir/node.log" 2>&1 </dev/null &
  NODE_PID[i]=$!
  PIDS+=("$!")
  printf '%s\n' "$!" >"$dir/pid"
  return 0
}

kill_node9() { # <id>：kill -9 + 收尸（模拟崩溃）
  local i="$1"
  local pid="${NODE_PID[$i]:-}"
  [[ -z "$pid" ]] && return 1
  kill -9 "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  NODE_PID[i]=""
  return 0
}

node_alive() { # <id>
  local pid="${NODE_PID[$1]:-}"
  [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null
}

alive_nodes_count() {
  local i n=0
  for i in 0 1 2; do node_alive "$i" && n=$((n + 1)); done
  printf '%s' "$n"
}

stop_cluster() {
  local i pid
  for i in 0 1 2; do
    pid="${NODE_PID[$i]:-}"
    [[ -n "$pid" ]] && kill -TERM "$pid" 2>/dev/null
  done
  sleep 0.5
  for i in 0 1 2; do
    pid="${NODE_PID[$i]:-}"
    [[ -n "$pid" ]] && kill -KILL "$pid" 2>/dev/null
  done
  wait 2>/dev/null || true
  for i in 0 1 2; do NODE_PID[i]=""; done
}

stop_pid() { # <pid>
  local pid="$1"
  [[ -z "$pid" ]] && return 0
  kill -TERM "$pid" 2>/dev/null || true
  sleep 0.2
  kill -KILL "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  return 0
}

demo_process_count() {
  local n
  n="$(pgrep -f "bustub-replica.*${DEMO_DIR}" 2>/dev/null | wc -l | tr -d ' ' || true)"
  printf '%s' "${n:-0}"
}

demo_listening_port_count() {
  local regex
  if [[ ${#ALL_PORTS[@]} -eq 0 ]]; then
    printf '0'
    return 0
  fi
  regex="$(printf '%s\n' "${ALL_PORTS[@]}" | paste -sd'|' -)"
  ss -ltn 2>/dev/null | awk 'NR>1 {print $4}' | grep -cE ":(${regex})$" || true
}

# ── 等待 / 探测（来源：scripts/linux/verify_pitr.sh:164-190）─────────────────
wait_readyz() { # <metrics_port> [tries, 每次 0.2s]
  local mport="$1" tries="${2:-$((STEP_TIMEOUT * 5))}" _
  for _ in $(seq 1 "$tries"); do
    if curl -fsS "http://127.0.0.1:$mport/readyz" >/dev/null 2>&1; then return 0; fi
    sleep 0.2
  done
  return 1
}

wait_leader() { # [tries] -> 打印 leader 端口
  local tries="${1:-$((STEP_TIMEOUT * 5))}" out _ 
  for _ in $(seq 1 "$tries"); do
    out="$(leader_port 2>/dev/null || true)"
    if [[ -n "$out" ]]; then
      printf '%s\n' "$out"
      return 0
    fi
    sleep 0.2
  done
  return 1
}

http_get() { # <url>：结果放 HTTP_BODY / HTTP_CODE（body 去掉结尾换行）
  local out
  out="$(curl -s -w $'\n%{http_code}' "$1" 2>/dev/null)" || true
  HTTP_CODE="${out##*$'\n'}"
  HTTP_BODY="${out%$'\n'*}"
  HTTP_BODY="${HTTP_BODY%$'\n'}"
}

raftctl() {
  "$RAFTCTL" --port "${PORTS[0]}" --port "${PORTS[1]}" --port "${PORTS[2]}" "$@"
}

leader_port() { raftctl --leader 2>/dev/null; }

leader_idx() { # <port> -> 0|1|2
  local p="$1" i
  for i in 0 1 2; do
    if [[ "${PORTS[$i]}" == "$p" ]]; then printf '%s' "$i"; return 0; fi
  done
  return 1
}

status_max_term() {
  raftctl --status 2>/dev/null | grep -oE 'term=[0-9]+' | cut -d= -f2 | sort -n | tail -1
}

status_leader_term() {
  raftctl --status 2>/dev/null | grep 'role=2' | head -1 | grep -oE 'term=[0-9]+' | cut -d= -f2
}

wait_log() { # <n> [timeout_ms] -> 成功打印 raftctl 输出，失败重试 1 次
  local n="$1" tmo="${2:-$((STEP_TIMEOUT * 1000))}" out="" rc=1 attempt
  for attempt in 1 2; do
    out="$(raftctl --wait-log "$n" --timeout-ms "$tmo" 2>&1)"
    rc=$?
    [[ "$rc" -eq 0 ]] && break
  done
  printf '%s' "$out"
  return "$rc"
}

wait_commit_ge() { # <metrics_port> <floor> -> 打印 commit_index
  local mp="$1" floor="$2" v="" _
  for _ in $(seq 1 100); do
    v="$(metric_int "$mp" raft_commit_index)"
    if [[ "$v" =~ ^[0-9]+$ && "$v" -ge "$floor" ]]; then printf '%s' "$v"; return 0; fi
    sleep 0.1
  done
  return 1
}

# ── 指标（来源：verify_pitr.sh:164-167；统一 awk '{print $NF}' 兼容无 label 指标）──
metric_value() { # <metrics_port> <name>
  curl -fsS "http://127.0.0.1:$1/metrics" 2>/dev/null |
    grep -E "^$2\{|^$2 " | head -1 | awk '{print $NF}'
}

metric_int() { # <metrics_port> <name>：去掉小数部分
  local v
  v="$(metric_value "$1" "$2")"
  printf '%s' "${v%%.*}"
}

metrics_dump() { # <node_id> -> $DEMO_DIR/metrics-node<id>.txt
  curl -fsS "http://127.0.0.1:${METRICS[$1]}/metrics" >"$DEMO_DIR/metrics-node$1.txt" 2>/dev/null
}

metric_from_dump() { # <node_id> <name>
  local f="$DEMO_DIR/metrics-node$1.txt"
  [[ -f "$f" ]] || return 1
  grep -E "^$2\{|^$2 " "$f" | head -1 | awk '{print $NF}'
}

metric_int_from_dump() { # <node_id> <name>
  local v
  v="$(metric_from_dump "$1" "$2")"
  printf '%s' "${v%%.*}"
}

# ── SQL（来源：verify_pitr.sh:192-207；SQL_PORTS 可切到恢复节点）──────────────
SQL_PORTS=""

sql_all() { # <stmt>
  timeout 30 "$SQLCLIENT" --ports "$SQL_PORTS" --sql "$1"
}

sql_scalar() { # <stmt> -> 第一行去空白（客户端最后一行固定是 OK，不能当结果）
  sql_all "$1" 2>/dev/null | sed -n '1p' | tr -d '[:space:]'
}

sql_rows() { # <table> -> 升序逗号串（checksum 口径）
  sql_all "SELECT v FROM $1;" 2>/dev/null |
    sed 's/[[:space:]]*$//' |
    grep -E '^[0-9]+$' |
    sort -n |
    paste -sd, -
}

# 查询类重试：选举/切换窗口内客户端可能瞬时失败（只重试只读查询，绝不重放写）
sql_scalar_retry() { # <stmt> [tries]
  local stmt="$1" tries="${2:-30}" v="" _
  for _ in $(seq 1 "$tries"); do
    v="$(sql_scalar "$stmt")"
    if [[ -n "$v" ]]; then printf '%s' "$v"; return 0; fi
    sleep 0.1
  done
  printf '%s' "$v"
  return 1
}

sql_rows_retry() { # <table> [tries]
  local table="$1" tries="${2:-30}" v="" _
  for _ in $(seq 1 "$tries"); do
    v="$(sql_rows "$table")"
    if [[ -n "$v" ]]; then printf '%s' "$v"; return 0; fi
    sleep 0.1
  done
  printf '%s' "$v"
  return 1
}

# ── 元数据解析（来源：verify_pitr.sh:206-233, 658-679）───────────────────────
snapshot_index_of() { sed -n 's/.*index=\([0-9][0-9]*\).*/\1/p' <<<"$1" | head -1; }
meta_field() { sed -n "s/^$2=//p" "$1" | head -1; }

hst_term() { # <hst_path> -> "term voted_for"；非法格式返回非 0
  python3 - "$1" <<'PY'
import struct, sys, zlib
path = sys.argv[1]
data = open(path, "rb").read()
if len(data) != 20:
    raise SystemExit(f"bad HST1 size {len(data)} != 20: {path}")
magic, version = struct.unpack_from("<IB", data, 0)
term, voted_for, crc = struct.unpack_from("<III", data, 8)
if magic != 0x31545348 or version != 1:
    raise SystemExit(f"bad HST1 magic/version: {path}")
if zlib.crc32(data[:16]) & 0xFFFFFFFF != crc:
    raise SystemExit(f"bad HST1 crc: {path}")
print(term, voted_for)
PY
}

check_restore_hst() { # <restore_dir> <snapshot_term>：HST1 合法 + term 不回退 + voted_for=-1
  local dir="$1" snap_term="$2" p out term voted rel
  for p in "$dir/hard_state.bin" "$dir/raft/hard_state.bin"; do
    rel="${p#"$dir/"}"
    if [[ ! -f "$p" ]]; then
      assert_file "hst_exists_${rel//\//_}" "$p"
      continue
    fi
    out="$(hst_term "$p" 2>&1)" || {
      _record_assert "hst_valid_${rel//\//_}" 0 "valid HST1" "$out"
      continue
    }
    term="${out%% *}"
    voted="${out##* }"
    assert_ge "hst_term_${rel//\//_}" "$term" "$snap_term"
    assert_eq "hst_voted_for_${rel//\//_}" "4294967295" "$voted"
  done
}

# ── PITR：快照 / 归档 / 恢复 / FENCE（移植自 scripts/linux/verify_pitr.sh）────
SNAP_OUT=""
SNAP_RC=1
SNAP_INDEX=""
SNAP_TERM=""
SNAP_LEADER=""
ARCHIVE_NOW_LOG=""
SEEDED_SEGMENTS=0
PITR_RC=1
EXTRA_PID=""
EXTRA_PORT=""
EXTRA_MPORT=""
EXTRA_TAG=""
FENCE_RC=""
FENCE_READYZ=""
FENCE_LOG=""

take_snapshot() { # 来源 verify_pitr.sh:304-320
  SNAP_OUT="$(raftctl --snapshot 2>&1)"
  SNAP_RC=$?
  SNAP_INDEX="$(snapshot_index_of "$SNAP_OUT")"
  return 0
}

wait_snapshot_archived() { # <index> <timeout_s>；来源 verify_pitr.sh:334-350
  local idx="$1" secs="${2:-8}" t0
  t0=$(_now_ms)
  while (( $(_now_ms) - t0 < secs * 1000 )); do
    if [[ -f "$STORE_DIR/$PREFIX/snapshots/snap-$idx/MANIFEST" &&
      -f "$STORE_DIR/$PREFIX/snapshots/snap-$idx/state.bin" &&
      -f "$STORE_DIR/$PREFIX/snapshots/snap-$idx/ARCHIVE_META" ]]; then
      return 0
    fi
    sleep 0.1
  done
  return 1
}

verify_archive_meta() { # <index>；来源 verify_pitr.sh:351-371
  local idx="$1"
  python3 - "$STORE_DIR/$PREFIX/snapshots/snap-$idx" <<'PY'
import pathlib, sys, zlib
gen = pathlib.Path(sys.argv[1])
def parse(path):
    fields = {}
    for line in path.read_text().splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            fields[k.strip()] = v.strip()
    return fields
manifest = parse(gen / "MANIFEST")
archive = parse(gen / "ARCHIVE_META")
state = (gen / "state.bin").read_bytes()
assert manifest["last_index"] == archive["index"], f"index mismatch {manifest['last_index']} != {archive['index']}"
assert manifest["last_term"] == archive["term"], "term mismatch"
assert int(manifest["state_bytes"]) == len(state) == int(archive["bytes"]), "state bytes mismatch"
crc = f"{zlib.crc32(state) & 0xFFFFFFFF:08x}"
assert crc == manifest["state_crc"] == archive["state_crc"], f"state crc mismatch {crc}"
print(f"index={manifest['last_index']} term={manifest['last_term']} bytes={len(state)} crc={crc}")
PY
}

seed_wal_archive() { # <leader_dir>；来源 verify_pitr.sh:381-399
  local dir="$1" f
  SEEDED_SEGMENTS=0
  mkdir -p "$dir/wal-archive"
  for f in "$dir"/raft/wal-*.log; do
    [[ -f "$f" ]] || continue
    cp -p "$f" "$dir/wal-archive/"
    SEEDED_SEGMENTS=$((SEEDED_SEGMENTS + 1))
  done
  if [[ -f "$dir/raft/wal_timeline.jsonl" ]]; then
    cp -p "$dir/raft/wal_timeline.jsonl" "$dir/wal-archive/"
  fi
  [[ "$SEEDED_SEGMENTS" -ge 1 ]]
}

archive_now() { # <leader_dir>；来源 verify_pitr.sh:401-421
  local dir="$1"
  ARCHIVE_NOW_LOG="$DEMO_DIR/archive_now.log"
  "$REPLICA" --id 0 --port "${PORTS[0]}" --peers "${PORTS[0]}" \
    --db "$dir/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hs.bin" --archive-dir "$dir/wal-archive" \
    --object-store-uri "$STORE_URI" --archive-prefix "$PREFIX" --archive-now \
    >"$ARCHIVE_NOW_LOG" 2>&1
  return $?
}

pitr_restore() { # <target_index> <out_dir>；来源 verify_pitr.sh:703-724
  local target="$1" out="$2"
  if "$PITR" restore --object-store-uri "$STORE_URI" --archive-prefix "$PREFIX" \
    --target-index "$target" --out "$out" >"$DEMO_DIR/pitr.log" 2>&1; then
    PITR_RC=0
  else
    PITR_RC=$?
  fi
  return 0
}

start_extra_node() { # <dir> <tag> [wait_ms]；来源 verify_pitr.sh:550-558（用 bustub-replica，SQL 状态机）
  local dir="$1" tag="$2" wait_ms="${3:-15000}"
  EXTRA_TAG="$tag"
  EXTRA_PORT="$(pick_unique_port)"
  EXTRA_MPORT="$(pick_unique_port)"
  ALL_PORTS+=("$EXTRA_PORT" "$EXTRA_MPORT")
  mkdir -p "$dir/db"
  "$REPLICA" --id 0 --port "$EXTRA_PORT" --peers "$EXTRA_PORT" --metrics-port "$EXTRA_MPORT" \
    --db "$dir/db/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hard_state.bin" --wait-ms "$wait_ms" --serve \
    >"$DEMO_DIR/$tag.node.log" 2>&1 </dev/null &
  EXTRA_PID=$!
  PIDS+=("$EXTRA_PID")
  return 0
}

wait_extra_ready() { # [tries]：恢复节点 /readyz 200 且进程未退出
  local tries="${1:-$((STEP_TIMEOUT * 5))}" _
  for _ in $(seq 1 "$tries"); do
    if ! kill -0 "$EXTRA_PID" 2>/dev/null; then return 1; fi
    if curl -fsS "http://127.0.0.1:$EXTRA_MPORT/readyz" >/dev/null 2>&1; then return 0; fi
    sleep 0.2
  done
  return 1
}

fence_negative_case() { # <src_dir> <tag>；来源 verify_pitr.sh:745-794
  local src="$1"
  local tag="$2"
  local dir="$DEMO_DIR/fence_$tag" port mport logf pid exited=0 rc=0 readyz_ever=0 _
  rm -rf "$dir"
  cp -a "$src" "$dir" 2>/dev/null
  rm -rf "$dir/db"
  rm -f "$dir/hard_state.bin" "$dir/raft/hard_state.bin"
  port="$(pick_unique_port)"
  mport="$(pick_unique_port)"
  ALL_PORTS+=("$port" "$mport")
  logf="$DEMO_DIR/fence_$tag.node.log"
  "$REPLICA" --id 0 --port "$port" --peers "$port" --metrics-port "$mport" \
    --db "$dir/db/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hard_state.bin" --wait-ms 5000 --serve >"$logf" 2>&1 </dev/null &
  pid=$!
  PIDS+=("$pid")
  for _ in $(seq 1 100); do
    if ! kill -0 "$pid" 2>/dev/null; then
      wait "$pid" 2>/dev/null
      rc=$?
      exited=1
      break
    fi
    if curl -fsS "http://127.0.0.1:$mport/readyz" >/dev/null 2>&1; then
      readyz_ever=1
      break
    fi
    sleep 0.2
  done
  [[ "$readyz_ever" -eq 1 ]] && kill -KILL "$pid" 2>/dev/null || true
  FENCE_RC="$rc"
  FENCE_READYZ="$readyz_ever"
  FENCE_LOG="$logf"
  return 0
}

# ── 初始化（现场目录 / trap / 计时）──────────────────────────────────────────
demo_init() {
  DEMO_DIR="$(mktemp -d /tmp/bustub-demo-XXXXXXXX)" || {
    _out "demo_init: mktemp 失败（/tmp 不可写？）"
    exit 2
  }
  STORE_DIR="$DEMO_DIR/objects"
  STORE_URI="file://$STORE_DIR"
  PREFIX="demo"
  mkdir -p "$STORE_DIR"
  : >"$DEMO_DIR/assertions.tsv"
  : >"$DEMO_DIR/steps.tsv"
  trap on_signal INT TERM
  trap demo_cleanup EXIT
  _out "  现场目录: $DEMO_DIR"
}

# ── 清理（trap EXIT；失败/超时/--keep 时保留现场）───────────────────────────
demo_cleanup() {
  local pid i
  for pid in "${PIDS[@]:-}"; do
    [[ -n "$pid" ]] && kill -TERM "$pid" 2>/dev/null
  done
  sleep 0.3
  for pid in "${PIDS[@]:-}"; do
    [[ -n "$pid" ]] && kill -KILL "$pid" 2>/dev/null
  done
  wait 2>/dev/null || true
  if [[ -n "$DEMO_DIR" ]]; then
    pkill -9 -f "bustub-replica.*${DEMO_DIR}" 2>/dev/null || true
    sleep 0.2
  fi
  local residual=0 listening=0
  if [[ -n "$DEMO_DIR" ]]; then
    residual="$(demo_process_count)"
  fi
  listening="$(demo_listening_port_count)"
  [[ "$listening" =~ ^[0-9]+$ ]] || listening=0
  if [[ "$residual" -gt 0 ]]; then
    _out "  ${C_RED}警告${C_RESET}: 仍有 $residual 个 demo 进程残留（已尝试 kill -9）"
  fi
  if [[ "$listening" -gt 0 ]]; then
    _out "  ${C_YELLOW}警告${C_RESET}: 仍有 $listening 个 demo 端口在监听"
  fi
  if [[ -n "$DEMO_DIR" ]]; then
    if [[ "$KEEP" -eq 1 || "$FAILS" -gt 0 || "$TIMEOUT_FLAG" -eq 1 ]]; then
      SCENE_KEPT=1
      _out ""
      _out "  现场保留: $DEMO_DIR"
      _out "  查看命令: ls $DEMO_DIR && tail -20 $DEMO_DIR/node*/node.log"
    else
      rm -rf "$DEMO_DIR"
      SCENE_KEPT=0
    fi
  fi
}

on_signal() {
  _out ""
  _out "  ${C_YELLOW}收到中断信号${C_RESET}：停止所有进程并保留现场"
  FAILS=$((FAILS + 1))
  exit 130
}

# ── 汇总：demo.json / summary.md / 证据表 ───────────────────────────────────
emit_report() { # <exit_code>
  local exit_code="$1"
  local result="PASS"
  [[ "$FAILS" -gt 0 ]] && result="FAIL"
  [[ "$TIMEOUT_FLAG" -eq 1 ]] && result="TIMEOUT"
  DEMO_EXIT_CODE="$exit_code" \
    DEMO_DIR="$DEMO_DIR" \
    DEMO_OUT_DIR="$OUT_DIR" \
    DEMO_SCENARIO="$SCENARIO" \
    DEMO_RESULT="$result" \
    DEMO_STARTED_AT="$STARTED_AT" \
    DEMO_DURATION_MS=$(( $(_now_ms) - START_MS )) \
    DEMO_KEEP="$KEEP" \
    DEMO_CI="$CI" \
    DEMO_FAILS="$FAILS" \
    DEMO_ASSERT_TOTAL="$ASSERT_TOTAL" \
    DEMO_ASSERT_PASS="$ASSERT_PASS" \
    DEMO_OS="$PLATFORM_OS" \
    DEMO_KERNEL="$PLATFORM_KERNEL" \
    DEMO_ARCH="$PLATFORM_ARCH" \
    DEMO_SCENE_KEPT="$SCENE_KEPT" \
    DEMO_INJECT="$INJECT_FAIL" \
    DEMO_PORT_BASE="$BASE_PORT" \
    python3 - <<'PY'
import json, os, shutil

env = os.environ
demo_dir = env["DEMO_DIR"]
out_dir = env.get("DEMO_OUT_DIR", "")

def read_tsv(path, ncols):
    rows = []
    try:
        with open(path, encoding="utf-8") as fh:
            for line in fh:
                line = line.rstrip("\n")
                if not line:
                    continue
                parts = line.split("\t")
                while len(parts) < ncols:
                    parts.append("")
                rows.append(parts[:ncols])
    except FileNotFoundError:
        pass
    return rows

steps = []
by_id = {}
for sid, name, ok, ms, obs_json, evidence in read_tsv(os.path.join(demo_dir, "steps.tsv"), 6):
    try:
        observations = json.loads(obs_json) if obs_json else {}
    except Exception:
        observations = {"raw": obs_json}
    step = {
        "id": int(sid),
        "name": name,
        "ok": ok == "1",
        "duration_ms": int(ms or 0),
        "observations": observations,
        "evidence": evidence,
        "assertions": [],
    }
    steps.append(step)
    by_id[step["id"]] = step

failures = []
for sid, name, ok, expected, actual in read_tsv(os.path.join(demo_dir, "assertions.tsv"), 5):
    step = by_id.get(int(sid))
    if step is None:
        continue
    assertion = {"name": name, "ok": ok == "1"}
    if ok != "1":
        assertion["expected"] = expected
        assertion["actual"] = actual
        failures.append({
            "step": int(sid),
            "step_name": step["name"],
            "assertion": name,
            "expected": expected,
            "actual": actual,
        })
    step["assertions"].append(assertion)

doc = {
    "schema": "bustub-demo/1",
    "scenario": env["DEMO_SCENARIO"],
    "result": env["DEMO_RESULT"],
    "exit_code": int(env["DEMO_EXIT_CODE"]),
    "started_at": env["DEMO_STARTED_AT"],
    "duration_ms": int(env["DEMO_DURATION_MS"]),
    "platform": {
        "os": env["DEMO_OS"],
        "kernel": env["DEMO_KERNEL"],
        "arch": env["DEMO_ARCH"],
    },
    "assertions_total": int(env["DEMO_ASSERT_TOTAL"]),
    "assertions_passed": int(env["DEMO_ASSERT_PASS"]),
    "steps": steps,
    "artifacts": {
        "dir": demo_dir,
        "keep": env["DEMO_KEEP"] == "1",
        "scene_kept": env["DEMO_SCENE_KEPT"] == "1",
        "json": "demo.json",
    },
    "inject_fail": env["DEMO_INJECT"],
    "failures": failures,
}

json_path = os.path.join(demo_dir, "demo.json")
with open(json_path, "w", encoding="utf-8") as fh:
    json.dump(doc, fh, ensure_ascii=False, indent=2)
    fh.write("\n")

lines = []
lines.append("# BusTub + Raft 5 分钟演示 · 运行记录")
lines.append("")
lines.append(f"- 结果: **{doc['result']}**（exit_code={doc['exit_code']}）")
lines.append(f"- 场景: `{doc['scenario']}`")
lines.append(f"- 开始: {doc['started_at']}")
lines.append(f"- 总耗时: {doc['duration_ms'] / 1000.0:.2f} s")
lines.append(f"- 断言: {doc['assertions_passed']}/{doc['assertions_total']} 通过")
lines.append(f"- 平台: {doc['platform']['os']} {doc['platform']['kernel']} {doc['platform']['arch']}")
lines.append(f"- 现场: `{demo_dir}`（{'保留' if doc['artifacts']['scene_kept'] else '已清理'}）")
if doc["inject_fail"] != "none":
    lines.append(f"- 故障注入: `{doc['inject_fail']}`")
lines.append("")
lines.append("| STEP | NAME | RESULT | TIME | EVIDENCE |")
lines.append("|---|---|---|---|---|")
for step in steps:
    evidence = (step["evidence"] or "").replace("|", "\\|")[:160]
    lines.append(
        f"| {step['id']} | {step['name']} | {'PASS' if step['ok'] else 'FAIL'} "
        f"| {step['duration_ms'] / 1000.0:.2f}s | {evidence} |"
    )
if failures:
    lines.append("")
    lines.append("## 失败断言")
    lines.append("")
    lines.append("| STEP | ASSERTION | EXPECTED | ACTUAL |")
    lines.append("|---|---|---|---|")
    for failure in failures:
        lines.append(
            f"| {failure['step']} | {failure['assertion']} | `{failure['expected']}` | `{failure['actual']}` |"
        )
summary_path = os.path.join(demo_dir, "summary.md")
with open(summary_path, "w", encoding="utf-8") as fh:
    fh.write("\n".join(lines) + "\n")

if out_dir:
    os.makedirs(out_dir, exist_ok=True)
    shutil.copyfile(json_path, os.path.join(out_dir, "demo.json"))
    shutil.copyfile(summary_path, os.path.join(out_dir, "summary.md"))

if env["DEMO_CI"] == "1":
    print(json.dumps(doc, ensure_ascii=False))
PY
  return 0
}

print_step_table() {
  local sid name ok ms obs evidence res line
  _out "$(printf '%-4s %-16s %-6s %-9s %s' "STEP" "NAME" "RESULT" "TIME" "EVIDENCE")"
  while IFS=$'\t' read -r sid name ok ms obs evidence; do
    [[ -n "$sid" ]] || continue
    res="PASS"
    [[ "$ok" != "1" ]] && res="FAIL"
    line="$(printf '%-4s %-16s %-6s %-9s %s' "$sid" "$name" "$res" \
      "$(awk -v ms="$ms" 'BEGIN{printf "%.2fs", ms/1000}')" \
      "$(printf '%s' "$evidence" | cut -c1-110)")"
    _out "$line"
  done <"$DEMO_DIR/steps.tsv"
}
