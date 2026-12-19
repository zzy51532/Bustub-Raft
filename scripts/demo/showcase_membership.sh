#!/usr/bin/env bash
# =============================================================================
# scripts/demo/showcase_membership.sh — BusTub 动态成员变更 SQL 现场演示（6 幕）
#
# 与 showcase_system.sh（静态 SQL 基线，固定 --peers、默认关闭动态成员）互补：
#   幕 1 启动 3 个 voter（--membership --peers p0,p1,p2）→ 3/3 /readyz、唯一 leader、
#        初始 simple config：voters [0,1,2]、learners []
#   幕 2 SQL 写入（CREATE + 5 行）→ leader 打一份带 CONFIG 的快照 → 快照后再写 3 行
#        （learner 必须走 CONFIG 快照 + 日志尾才能追平）
#   幕 3 空盘 learner 3、4 分别以 --join <当前 leader> 入群（不带 --peers），等 leader 的
#        --membership --json 显示 learners=[3,4] 且 lag=0；确认 voters 仍 [0,1,2]、
#        SQL 行数不变，并检查 learner 的 snapshot_index/log_last_index 证明快照+尾巴
#   幕 4 promote 3,4：--promote 3,4 --wait-change → joint → 自动 C_new；
#        期间后台轮询 --membership --json 记录 phase（窗口短，不硬断言必采到 joint）；
#        断言最终 stable simple、latest/committed/applied voters [0,1,2,3,4]、learners []
#   幕 5 kill -9 当前 leader（可能是 3/4 中的新 voter）→ 剩余多数派选主、term 递增、
#        SQL 行数不变 → 被 kill 节点从盘重启（不带 --peers/--join）追平 → --remove 3,4
#        回到 3 voters [0,1,2]（leader 自移除由 raftctl --wait-change 收口）
#   幕 6 空盘 learner 5 --join → 追平 → --replace <当前 leader>=5 → 旧 leader retired
#        （--membership --json retired=true 且非 leader；SQL 请求不被接受；从盘重启仍
#        retired 且不服务）→ 新 3 voters 数据仍在且可继续写入 → 收尾无残留进程/端口
#
# 所有动作都是真实进程（bustub-replica / bustub-sql-client / raftctl），不编译、不 mock、不依赖 jq。
# 只支持 Linux / WSL2。退出码：0=全部 PASS，1=断言失败，2=预检/参数错误，3=--deadline 超时。
# 失败/超时/--keep 保留现场并打印路径；成功默认清理。/var/tmp 默认不写仓库 artifacts/。
# --ci 时 stdout 只输出一行 JSON（schema bustub-demo/membership/1），人类输出走 stderr。
# =============================================================================
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
BIN_DIR="$BUILD_DIR/bin"
REPLICA="$BIN_DIR/bustub-replica"
SQLCLIENT="$BIN_DIR/bustub-sql-client"
RAFTCTL="$BIN_DIR/raftctl"

# 固定非空 token：所有 replica / raftctl / sql-client 一致。
TOKEN="demo-membership-token"
SCENARIO="membership"
TOTAL_STEPS=6

CI=0
KEEP=0
CLR_OFF=0
PACE=1.0
BASE_PORT=0
DEADLINE_S=90
STEP_TIMEOUT=25
OUT_DIR=""

DEMO_DIR=""
POLLER_PID=""
POLL_STOP=""
PHASE_POLL_DIR=""

# 连续 ID 0..5：3,4 为两个 learner，5 为换机新 learner；SQL client 始终传完整 6 个 raft 端口。
RAFT_PORTS=()
METRICS_PORTS=()
ALL_PORTS=()
PEERS_INITIAL=""
SQL_PORTS=""
NODE_PIDS=("" "" "" "" "" "")
ALL_PIDS=()

# 断言/步骤状态
FAILS=0
ASSERT_TOTAL=0
ASSERT_PASS=0
STEP_ASSERT_TOTAL=0
STEP_ASSERT_PASS=0
STEP_FAILS=0
STEP_OK=1
STEP_OPEN=0
CURRENT_STEP=0
STEP_NAME=""
STEP_TITLE=""
STEP_T0_MS=0
STEP_EVIDENCE=""
OBS_KEYS=()
OBS_VALS=()
FATAL=0
TIMEOUT_FLAG=0
SCENE_KEPT=0
START_MS=0
STARTED_AT=""
DURATION_MS=0
EXIT_CODE=0
RESULT_LABEL=""
PLATFORM_OS=""
PLATFORM_KERNEL=""
PLATFORM_ARCH=""

# 运行报告信息（由各幕写入；失败提前退出时允许为空 → JSON null）
INITIAL_REV=""
REV_JOIN3=""
REV_JOIN4=""
REV_PROMOTE=""
REV_REMOVE=""
REV_JOIN5=""
REV_REPLACE=""
FINAL_REV=""
FINAL_VOTERS_CSV=""
FINAL_LEARNERS_CSV=""
SNAP_INDEX=""
OLD_LEADER_ID=""
REPLACED_BY=""

# 颜色（默认空串，setup_colors 决定是否填 ANSI）
C_RESET="" C_BOLD="" C_CYAN="" C_GREEN="" C_RED="" C_YELLOW="" C_DIM=""

# ── 参数解析 ────────────────────────────────────────────────────────────────
usage() {
  cat <<'EOF'
用法: bash scripts/demo/showcase_membership.sh [选项]

动态成员变更 SQL 现场演示（6 幕，全部真实进程）：
  1 启动 3 个 voter（--membership --peers p0,p1,p2；初始 simple voters=[0,1,2]）
  2 SQL 写入 + leader 快照（带 CONFIG）+ 尾部写（5 行 → 快照 → 3 行）
  3 空盘 learner 3、4 以 --join <leader> 入群（不带 --peers）→ 快照+日志尾追平（voters 仍 3）
  4 promote 3,4：joint → 自动 C_new（5 voters simple，learners 清空）
  5 kill -9 当前 leader → 多数派选主 → SQL 查询 → 盘上重启追平 → remove 3,4（5→3）
  6 learner 5 --join → replace 当前 leader=5 → 旧 leader retired（SQL 拒绝/重启仍 retired）
    → 新 3 voters 继续读写 → 收尾无残留进程/端口
与静态 SQL 基线 showcase_system.sh（固定 --peers、默认关闭动态成员）互补。

选项:
  --ci                 无颜色；人类输出走 stderr；stdout 只输出一行 JSON
                       （schema=bustub-demo/membership/1）
  --out <dir>          额外输出 demo.json / summary.md（相对路径相对仓库根解析）
  --keep               成功也保留现场目录（失败/超时总是保留）
  --pace <秒>          每幕停顿供现场讲述（默认 1.0；--ci 强制 0）
  --base-port <P>      固定端口：raft P..P+5 / metrics P+100..P+105；
                       不传则自动选 12 个空闲端口
  --deadline <秒>      总时长上限（默认 90；超时退出码 3 并保留现场）
  --timeout <秒>       单步/单次等待超时（默认 25；也用作 raftctl --timeout-ms）
  --no-color           关闭 ANSI 颜色（NO_COLOR=1 等效）
  -h, --help           打印本帮助

退出码: 0=全部 PASS | 1=有断言失败 | 2=预检/参数错误 | 3=--deadline 超时
环境变量: BUILD_DIR（默认 <仓库>/build-linux）；NO_COLOR=1 等效 --no-color
默认现场目录: /var/tmp/bustub_demo_membership.XXXXXX
  （不回写仓库 artifacts/；成功默认清理，失败/超时/--keep 保留并打印日志路径）

示例:
  bash scripts/demo/showcase_membership.sh --ci --out /var/tmp/demo_membership
  bash scripts/demo/showcase_membership.sh --pace 2 --keep --base-port 28600
EOF
}

_need_arg() { # <option> <value>
  if [[ $# -lt 2 || -z "${2:-}" ]]; then
    echo "showcase_membership: $1 需要一个参数" >&2
    usage >&2
    exit 2
  fi
}

parse_args() {
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --ci) CI=1; CLR_OFF=1; PACE=0; shift ;;
      --keep) KEEP=1; shift ;;
      --no-color) CLR_OFF=1; shift ;;
      --pace) _need_arg "$1" "${2:-}"; PACE="$2"; shift 2 ;;
      --pace=*) PACE="${1#*=}"; shift ;;
      --base-port) _need_arg "$1" "${2:-}"; BASE_PORT="$2"; shift 2 ;;
      --base-port=*) BASE_PORT="${1#*=}"; shift ;;
      --out) _need_arg "$1" "${2:-}"; OUT_DIR="$2"; shift 2 ;;
      --out=*) OUT_DIR="${1#*=}"; shift ;;
      --deadline) _need_arg "$1" "${2:-}"; DEADLINE_S="$2"; shift 2 ;;
      --deadline=*) DEADLINE_S="${1#*=}"; shift ;;
      --timeout) _need_arg "$1" "${2:-}"; STEP_TIMEOUT="$2"; shift 2 ;;
      --timeout=*) STEP_TIMEOUT="${1#*=}"; shift ;;
      -h | --help) usage; exit 0 ;;
      *)
        echo "showcase_membership: 未知参数: $1" >&2
        usage >&2
        exit 2
        ;;
    esac
  done
  if ! [[ "$BASE_PORT" =~ ^[0-9]+$ ]]; then
    echo "showcase_membership: --base-port 必须是非负整数（收到 $BASE_PORT）" >&2
    exit 2
  fi
  if (( BASE_PORT > 0 && BASE_PORT + 105 > 65535 )); then
    echo "showcase_membership: --base-port $BASE_PORT 超出范围（需要 P+105 <= 65535）" >&2
    exit 2
  fi
  if ! [[ "$STEP_TIMEOUT" =~ ^[0-9]+$ ]] || (( STEP_TIMEOUT < 1 )); then
    echo "showcase_membership: --timeout 必须是正整数秒（收到 $STEP_TIMEOUT）" >&2
    exit 2
  fi
  if ! [[ "$DEADLINE_S" =~ ^[0-9]+$ ]] || (( DEADLINE_S < 1 )); then
    echo "showcase_membership: --deadline 必须是正整数秒（收到 $DEADLINE_S）" >&2
    exit 2
  fi
  if ! [[ "$PACE" =~ ^[0-9]+([.][0-9]+)?$ ]]; then
    echo "showcase_membership: --pace 必须是非负数秒（收到 $PACE）" >&2
    exit 2
  fi
  if [[ "$CI" -eq 1 ]]; then PACE=0; fi
  if [[ -n "$OUT_DIR" ]]; then
    if [[ "$OUT_DIR" != /* ]]; then OUT_DIR="$ROOT/$OUT_DIR"; fi
    if ! mkdir -p "$OUT_DIR" 2>/dev/null; then
      echo "showcase_membership: 无法创建 --out 目录: $OUT_DIR" >&2
      exit 2
    fi
  fi
  return 0
}

# ── 时间 / 输出 / 颜色 ──────────────────────────────────────────────────────
_now_ms() { date +%s%3N; }

_out() { # 人类可读输出：CI 模式走 stderr（stdout 只留给一行 JSON）
  if [[ "$CI" -eq 1 ]]; then
    printf '%s\n' "$*" >&2
  else
    printf '%s\n' "$*"
  fi
}

_sanitize() { printf '%s' "$1" | tr '\n\t' '  '; }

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
  printf '%s\t%s\t%s\t%s\t%s\n' "$CURRENT_STEP" "$name" "$ok" "$expected" "$actual" \
    >>"$DEMO_DIR/assertions.tsv"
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

assert_contains() { # <name> <haystack> <needle>
  local ok=0
  [[ "$2" == *"$3"* ]] && ok=1
  _record_assert "$1" "$ok" "contains '$3'" "$2"
  [[ "$ok" -eq 1 ]]
}

assert_match() { # <name> <ERE> <actual>
  local ok=0
  [[ "$3" =~ $2 ]] && ok=1
  _record_assert "$1" "$ok" "match /$2/" "$3"
  [[ "$ok" -eq 1 ]]
}

assert_ok() { # <name> <exit_code>：exit_code == 0
  assert_eq "$1" "0" "$2"
}

assert_ok_detail() { # <name> <rc> <detail>：rc == 0，失败时把 detail 带进证据
  local ok=0
  [[ "$2" =~ ^[0-9]+$ && "$2" -eq 0 ]] && ok=1
  _record_assert "$1" "$ok" "rc=0" "rc=${2:-?} (${3:-})"
  [[ "$ok" -eq 1 ]]
}

fatal() { # <reason>：记录失败并中止后续幕（依赖已断）
  _record_assert "fatal_${CURRENT_STEP}" 0 "no fatal" "$1"
  FATAL=1
  _out "  ${C_RED}中止${C_RESET}: $1"
  return 1
}

obs() { # <key> <human_value>：进 JSON observations 与证据表
  OBS_KEYS+=("$1")
  OBS_VALS+=("$2")
  STEP_EVIDENCE="${STEP_EVIDENCE}${1}=$(_sanitize "$2"); "
  _out "  观察: $(_sanitize "$2")"
}

act() { # <human_text>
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

step_end() {
  [[ "$STEP_OPEN" -eq 1 ]] || return 0
  STEP_OPEN=0
  local duration_ms=$(( $(_now_ms) - STEP_T0_MS ))
  local obs_json="{}" args=() i
  if [[ ${#OBS_KEYS[@]} -gt 0 ]]; then
    for i in "${!OBS_KEYS[@]}"; do
      args+=("${OBS_KEYS[$i]}=${OBS_VALS[$i]}")
    done
    obs_json="$(json_obj "${args[@]}")"
  fi
  printf '%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$CURRENT_STEP" "$STEP_NAME" "$STEP_OK" "$duration_ms" "$obs_json" \
    "$(_sanitize "$STEP_EVIDENCE")" >>"$DEMO_DIR/steps.tsv"
  if [[ "$STEP_FAILS" -eq 0 ]]; then
    _out "  结论: ${C_GREEN}PASS${C_RESET} ${STEP_ASSERT_PASS}/${STEP_ASSERT_TOTAL} 断言, 耗时 ${duration_ms}ms"
  else
    _out "  结论: ${C_RED}FAIL${C_RESET} ${STEP_ASSERT_PASS}/${STEP_ASSERT_TOTAL} 断言通过, 失败 ${STEP_FAILS} 项, 耗时 ${duration_ms}ms"
  fi
  if [[ "$CI" -eq 0 ]]; then
    sleep "$PACE" 2>/dev/null || true
  fi
  return 0
}

run_step() { # <function>：调用一幕，保证 step_end 一定被记录
  local fn="$1" rc
  "$fn"
  rc=$?
  if [[ "$STEP_OPEN" -eq 1 ]]; then step_end; fi
  return "$rc"
}

_deadline_exceeded() {
  (( DEADLINE_S > 0 )) && (( $(_now_ms) - START_MS > DEADLINE_S * 1000 ))
}

deadline_check() {
  if _deadline_exceeded; then
    TIMEOUT_FLAG=1
    _out "  ${C_YELLOW}超时保护${C_RESET}: 已耗时 $(( $(_now_ms) - START_MS ))ms > --deadline ${DEADLINE_S}s，跳过剩余幕并保留现场"
    return 1
  fi
  return 0
}

step_gate() {
  if [[ "$FATAL" -ne 0 || "$TIMEOUT_FLAG" -ne 0 ]]; then return 1; fi
  deadline_check
}

# ── 预检 / 端口 ─────────────────────────────────────────────────────────────
preflight() {
  PLATFORM_OS="$(uname -s)"
  PLATFORM_KERNEL="$(uname -r)"
  PLATFORM_ARCH="$(uname -m)"
  if [[ "$PLATFORM_OS" != "Linux" ]]; then
    _out "preflight: 本演示只支持 Linux / WSL2（当前 uname -s=$PLATFORM_OS）。"
    return 2
  fi
  local tool
  for tool in "$REPLICA" "$SQLCLIENT" "$RAFTCTL"; do
    if [[ ! -x "$tool" ]]; then
      _out "preflight: 缺少可执行文件 $tool"
      _out "           本演示不编译；先构建：cmake --build ${BUILD_DIR:-$ROOT/build-linux} -j\"\$(nproc)\" --target bustub-replica bustub-sql-client raftctl"
      return 2
    fi
  done
  for tool in curl python3 pgrep ss timeout; do
    if ! command -v "$tool" >/dev/null 2>&1; then
      _out "preflight: 缺少运行时依赖 $tool"
      return 2
    fi
  done
  local residual
  residual="$(pgrep -af 'bustub-replica.*bustub_demo_membership\.' 2>/dev/null | grep -v 'showcase_membership.sh' | head -5 || true)"
  if [[ -n "$residual" ]]; then
    _out "preflight: 发现上一场动态成员 demo 残留进程，先清理再演示："
    _out "$residual"
    _out "           pkill -9 -f 'bustub-replica.*bustub_demo_membership\\.'"
    return 2
  fi
  return 0
}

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

port_free() { # <port> -> 0 表示可绑定（SO_REUSEADDR：仅剩 TIME_WAIT 不算占用；活跃 LISTEN 仍失败）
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

ports_init() {
  local attempt arr i n ok
  for attempt in 1 2 3; do
    if (( BASE_PORT > 0 )); then
      for i in 0 1 2 3 4 5; do
        RAFT_PORTS[$i]=$((BASE_PORT + i))
        METRICS_PORTS[$i]=$((BASE_PORT + 100 + i))
      done
      for i in "${RAFT_PORTS[@]}" "${METRICS_PORTS[@]}"; do
        if ! port_free "$i"; then
          _out "preflight: --base-port ${BASE_PORT} 的端口 $i 已被占用（换一个 base 或去掉 --base-port 用随机端口）"
          return 2
        fi
      done
      break
    fi
    arr=()
    read -r -a arr <<<"$(pick_ports 12)"
    n="$(printf '%s\n' "${arr[@]:-}" | sort -u | wc -l | tr -d ' ')"
    if [[ "${#arr[@]}" -eq 12 && "$n" -eq 12 ]]; then
      ok=1
      for i in "${arr[@]}"; do port_free "$i" || ok=0; done
      if [[ "$ok" -eq 1 ]]; then
        for i in 0 1 2 3 4 5; do
          RAFT_PORTS[$i]="${arr[$i]}"
          METRICS_PORTS[$i]="${arr[$((6 + i))]}"
        done
        break
      fi
    fi
  done
  if [[ "${#RAFT_PORTS[@]}" -ne 6 || "${#METRICS_PORTS[@]}" -ne 6 ]]; then
    _out "preflight: 取空闲端口失败"
    return 2
  fi
  ALL_PORTS=("${RAFT_PORTS[@]}" "${METRICS_PORTS[@]}")
  PEERS_INITIAL="${RAFT_PORTS[0]},${RAFT_PORTS[1]},${RAFT_PORTS[2]}"
  SQL_PORTS="$(IFS=,; printf '%s' "${RAFT_PORTS[*]}")"
  return 0
}

# ── 现场目录 / JSON 检查器（mem.py）/ 清理 / 信号 ───────────────────────────
init_workdir() {
  DEMO_DIR="$(mktemp -d /var/tmp/bustub_demo_membership.XXXXXX 2>/dev/null ||
    mktemp -d /tmp/bustub_demo_membership.XXXXXX 2>/dev/null)" || {
    echo "showcase_membership: mktemp 失败（/var/tmp 与 /tmp 不可写？）" >&2
    exit 2
  }
  mkdir -p "$DEMO_DIR/status"
  PHASE_POLL_DIR="$DEMO_DIR/phase-poll"
  POLL_STOP="$DEMO_DIR/phase-poll.stop"
  : >"$DEMO_DIR/assertions.tsv"
  : >"$DEMO_DIR/steps.tsv"
  : >"$DEMO_DIR/phases.txt"
  # 只读 JSON 检查器：所有 raftctl --membership --json 字段判断都走这里（不依赖 jq）。
  cat >"$DEMO_DIR/mem.py" <<'PY'
#!/usr/bin/env python3
"""showcase_membership.sh 的只读 JSON 字段检查器（解析单个 raftctl --membership --json 对象）。"""
import json
import sys


def fail(msg):
    print(msg)
    sys.exit(1)


def load(path):
    try:
        with open(path, encoding="utf-8") as fh:
            lines = [ln for ln in fh.read().splitlines() if ln.strip()]
    except OSError as exc:
        fail(f"cannot read {path}: {exc}")
    if not lines:
        fail(f"empty membership JSON: {path}")
    try:
        return json.loads(lines[0])
    except Exception as exc:  # noqa: BLE001
        fail(f"invalid membership JSON in {path}: {exc}")


def sorted_ids(values):
    return sorted(int(x) for x in values)


def csv_ids(text):
    return sorted(int(x) for x in text.replace(" ", "").split(",") if x != "")


def fmt(val):
    if val is None:
        return ""
    if isinstance(val, bool):
        return "true" if val else "false"
    if isinstance(val, list):
        return ",".join(str(x) for x in val)
    return str(val)


def lookup(obj, path):
    cur = obj
    for part in path.split("."):
        if not isinstance(cur, dict) or part not in cur:
            raise KeyError(path)
        cur = cur[part]
    return cur


def cmd_get(args):
    if len(args) != 2:
        fail("usage: mem.py get <file> <path>")
    doc = load(args[0])
    try:
        val = lookup(doc, args[1])
    except KeyError:
        fail(f"missing field {args[1]}")
    print(fmt(val))


def cmd_stable(args):
    # latest/committed/applied 必须都稳定在同一个 simple 配置，且等于期望的 voter/learner 集合。
    if len(args) != 4:
        fail("usage: mem.py stable <file> <min_rev> <voters_csv> <learners_csv>")
    path, min_rev, exp_v, exp_l = args[0], int(args[1]), csv_ids(args[2]), csv_ids(args[3])
    doc = load(path)
    problems = []
    if doc.get("phase") != "simple":
        problems.append(f"phase={doc.get('phase')}")
    if doc.get("has_pending_config"):
        problems.append("has_pending_config=true")
    revs, idxs = set(), set()
    for name in ("latest", "committed", "applied"):
        cfg = doc.get(name)
        if not isinstance(cfg, dict):
            problems.append(f"{name}=null")
            continue
        if cfg.get("joint"):
            problems.append(f"{name}.joint=true")
        got_v = sorted_ids(cfg.get("voters", []))
        got_l = sorted_ids(cfg.get("learners", []))
        if got_v != exp_v:
            problems.append(f"{name}.voters={fmt(got_v)} expected={fmt(exp_v)}")
        if got_l != exp_l:
            problems.append(f"{name}.learners={fmt(got_l)} expected={fmt(exp_l)}")
        rev, idx = cfg.get("revision"), cfg.get("index")
        revs.add(rev)
        idxs.add(idx)
        if not isinstance(rev, int) or rev < min_rev:
            problems.append(f"{name}.revision={rev} < {min_rev}")
    if len(revs) > 1:
        problems.append(f"revisions differ: {sorted(x for x in revs if x is not None)}")
    if len(idxs) > 1:
        problems.append(f"config indexes differ: {sorted(x for x in idxs if x is not None)}")
    if problems:
        fail("; ".join(problems))
    c = doc["committed"]
    print(f"rev={c['revision']} idx={c['index']} voters={fmt(sorted_ids(c.get('voters', [])))} "
          f"learners={fmt(sorted_ids(c.get('learners', [])))}")


def cmd_learner(args):
    # learner 自己的视角：applied==committed、simple、非 retired/joiner，且自己在 applied.learners 中。
    if len(args) != 3:
        fail("usage: mem.py learner <file> <node_id> <min_rev>")
    path, node, min_rev = args[0], int(args[1]), int(args[2])
    doc = load(path)
    problems = []
    if doc.get("node_id") != node:
        problems.append(f"node_id={doc.get('node_id')} expected={node}")
    if doc.get("retired"):
        problems.append("retired=true")
    if doc.get("joiner"):
        problems.append("joiner=true")
    if doc.get("phase") != "simple":
        problems.append(f"phase={doc.get('phase')}")
    committed, applied = doc.get("committed"), doc.get("applied")
    if not isinstance(committed, dict):
        problems.append("committed=null")
    if not isinstance(applied, dict):
        problems.append("applied=null")
    if isinstance(committed, dict) and isinstance(applied, dict):
        if applied.get("joint") or committed.get("joint"):
            problems.append("joint=true")
        if applied.get("revision") != committed.get("revision"):
            problems.append(f"applied.revision={applied.get('revision')} != committed.revision={committed.get('revision')}")
        if not isinstance(applied.get("revision"), int) or applied.get("revision", -1) < min_rev:
            problems.append(f"applied.revision={applied.get('revision')} < {min_rev}")
        if node not in [int(x) for x in applied.get("learners", [])]:
            problems.append(f"node {node} not in applied.learners={fmt(applied.get('learners'))}")
    if problems:
        fail("; ".join(problems))
    print(f"node={node} rev={applied.get('revision')} snap={doc.get('snapshot_index')} "
          f"log={doc.get('log_last_index')} commit={doc.get('commit_index')} applied={doc.get('last_applied')}")


def cmd_peerzero(args):
    # leader 视角：peer 存在、角色匹配、lag_entries=0（追平）。
    if len(args) != 3:
        fail("usage: mem.py peerzero <leader_file> <peer_id> <role>")
    path, peer, role = args[0], int(args[1]), args[2]
    doc = load(path)
    peers = doc.get("peers") or []
    for p in peers:
        if int(p.get("id", -1)) == peer:
            ok = p.get("role") == role and int(p.get("lag_entries", -1)) == 0
            print(f"leader_node={doc.get('node_id')} peer={peer} role={p.get('role')} "
                  f"match={p.get('match_index')} next={p.get('next_index')} "
                  f"lag={p.get('lag_entries')} log_last={doc.get('log_last_index')}")
            sys.exit(0 if ok else 1)
    fail(f"peer {peer} missing (peers={fmt([p.get('id') for p in peers])})")


def cmd_retired(args):
    # retired=true 且不是 leader（不竞选、不服务）。
    if len(args) != 1:
        fail("usage: mem.py retired <file>")
    doc = load(args[0])
    retired = bool(doc.get("retired"))
    role = doc.get("role")
    ok = retired and isinstance(role, int) and role != 2
    latest = doc.get("latest") or {}
    print(f"node={doc.get('node_id')} role={role} term={doc.get('term')} retired={fmt(retired)} "
          f"leader_id={doc.get('leader_id')} latest_rev={latest.get('revision')}")
    sys.exit(0 if ok else 1)


def cmd_phase(args):
    # 供 promote 期间的轮询落盘：phase<TAB>revision<TAB>node_id。
    if len(args) != 1:
        fail("usage: mem.py phase <file>")
    doc = load(args[0])
    c = doc.get("committed") or doc.get("latest") or {}
    print(f"{doc.get('phase')}\t{c.get('revision')}\t{doc.get('node_id')}")


def main():
    table = {
        "get": cmd_get,
        "stable": cmd_stable,
        "learner": cmd_learner,
        "peerzero": cmd_peerzero,
        "retired": cmd_retired,
        "phase": cmd_phase,
    }
    if len(sys.argv) < 2 or sys.argv[1] not in table:
        fail("usage: mem.py <get|stable|learner|peerzero|retired|phase> ...")
    try:
        table[sys.argv[1]](sys.argv[2:])
    except SystemExit:
        raise
    except Exception as exc:  # noqa: BLE001
        fail(f"mem.py {sys.argv[1]}: {exc}")


main()
PY
  trap on_signal INT TERM
  trap cleanup EXIT
  _out "  现场目录: $DEMO_DIR"
}

on_signal() {
  _out ""
  _out "  ${C_YELLOW}收到中断信号${C_RESET}：停止所有进程并保留现场"
  FAILS=$((FAILS + 1))
  exit 130
}

stop_phase_poller() {
  [[ -n "${POLLER_PID:-}" ]] || return 0
  touch "$POLL_STOP" 2>/dev/null || true
  wait "$POLLER_PID" 2>/dev/null || true
  POLLER_PID=""
  return 0
}

cleanup() {
  trap - EXIT INT TERM
  local pid
  if [[ -n "${POLLER_PID:-}" ]]; then
    touch "$POLL_STOP" 2>/dev/null || true
    wait "$POLLER_PID" 2>/dev/null || true
    POLLER_PID=""
  fi
  for pid in "${ALL_PIDS[@]:-}"; do
    [[ -n "$pid" ]] && kill -TERM "$pid" 2>/dev/null || true
  done
  sleep 0.2
  for pid in "${ALL_PIDS[@]:-}"; do
    [[ -n "$pid" ]] && kill -KILL "$pid" 2>/dev/null || true
  done
  if [[ -n "$DEMO_DIR" ]]; then
    pkill -9 -f "bustub-replica.*${DEMO_DIR}" 2>/dev/null || true
  fi
  wait 2>/dev/null || true
  if [[ -n "$DEMO_DIR" && -d "$DEMO_DIR" ]]; then
    if [[ "$KEEP" -eq 1 || "$FAILS" -gt 0 || "$TIMEOUT_FLAG" -eq 1 || "$SCENE_KEPT" -eq 1 ]]; then
      SCENE_KEPT=1
      _out ""
      _out "  现场保留: $DEMO_DIR"
      _out "  查看命令: ls $DEMO_DIR && tail -20 $DEMO_DIR/node*/node.log"
    else
      rm -rf "$DEMO_DIR"
    fi
  fi
}

# ── 进程管理（6 个连续节点；join/restart 不带 --peers）──────────────────────
_spawn_node() { # <id> <voter|join|restart> [seed_port]
  local id="$1" mode="$2" seed="${3:-}" dir
  dir="$DEMO_DIR/node$id"
  mkdir -p "$dir"
  local -a args=(--membership --id "$id" --port "${RAFT_PORTS[$id]}" --advertise-host 127.0.0.1 --auth-token "$TOKEN")
  case "$mode" in
    voter) args+=(--peers "$PEERS_INITIAL") ;;
    join) args+=(--join "127.0.0.1:$seed") ;;
    restart) ;;
    *) _out "  ${C_RED}内部错误${C_RESET}: 未知启动模式 $mode"; return 1 ;;
  esac
  args+=(--db "$dir/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" --hard-state "$dir/hs.bin"
    --metrics-port "${METRICS_PORTS[$id]}" --serve --wait-ms 500)
  printf '\n===== launch id=%s mode=%s seed=%s at %s =====\n' "$id" "$mode" "${seed:-}" "$(date -Iseconds)" >>"$dir/node.log"
  "$REPLICA" "${args[@]}" >>"$dir/node.log" 2>&1 </dev/null &
  local pid=$!
  NODE_PIDS[$id]="$pid"
  ALL_PIDS+=("$pid")
  printf '%s\n' "$pid" >"$dir/pid"
  return 0
}

kill_node9() { # <id>：kill -9 + 收尸（模拟崩溃）
  local id="$1" pid
  pid="${NODE_PIDS[$id]:-}"
  [[ -n "$pid" ]] || return 1
  kill -9 "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  NODE_PIDS[$id]=""
  return 0
}

node_alive() { # <id>
  local pid="${NODE_PIDS[$1]:-}"
  [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null
}

alive_count() { # <ids_csv>
  local ids="$1" id n=0
  for id in ${ids//,/ }; do
    node_alive "$id" && n=$((n + 1))
  done
  printf '%s' "$n"
}

stop_node() { # <id>：TERM → 稍等 → KILL → 收尸
  local id="$1" pid _
  pid="${NODE_PIDS[$id]:-}"
  [[ -n "$pid" ]] || return 0
  kill -TERM "$pid" 2>/dev/null || true
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.05
  done
  kill -KILL "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  NODE_PIDS[$id]=""
  return 0
}

stop_all_nodes() {
  local id pid _
  for id in 0 1 2 3 4 5; do
    pid="${NODE_PIDS[$id]:-}"
    [[ -n "$pid" ]] && kill -TERM "$pid" 2>/dev/null || true
  done
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    local alive=0
    for id in 0 1 2 3 4 5; do
      pid="${NODE_PIDS[$id]:-}"
      if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then alive=1; fi
    done
    [[ "$alive" -eq 0 ]] && break
    sleep 0.05
  done
  for id in 0 1 2 3 4 5; do
    pid="${NODE_PIDS[$id]:-}"
    [[ -n "$pid" ]] && kill -KILL "$pid" 2>/dev/null || true
  done
  wait 2>/dev/null || true
  for id in 0 1 2 3 4 5; do NODE_PIDS[$id]=""; done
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

# ── 等待 / 探测 ─────────────────────────────────────────────────────────────
wait_readyz() { # <metrics_port> [tries, 每次 0.2s]
  local mport="$1" tries="${2:-$((STEP_TIMEOUT * 5))}" _
  for _ in $(seq 1 "$tries"); do
    if curl -fsS -m 1 "http://127.0.0.1:$mport/readyz" >/dev/null 2>&1; then return 0; fi
    if _deadline_exceeded; then return 1; fi
    sleep 0.2
  done
  return 1
}

wait_all_readyz() { # <ids_csv> [timeout_s]：同一轮 3 个 /readyz 都 200 才算成功
  local ids="$1" tmo="${2:-$STEP_TIMEOUT}" end id ok count code last=""
  end=$(( $(_now_ms) + tmo * 1000 ))
  while :; do
    ok=1
    count=0
    last=""
    for id in ${ids//,/ }; do
      code="$(curl -s -o /dev/null -m 1 -w '%{http_code}' "http://127.0.0.1:${METRICS_PORTS[$id]}/readyz" 2>/dev/null || true)"
      if [[ "$code" == "200" ]]; then count=$((count + 1)); else ok=0; fi
      last="${last}node${id}=${code:-000} "
    done
    if [[ "$ok" -eq 1 ]]; then
      printf '%s/%s ready (%s)' "$count" "$(awk -F, '{print NF}' <<<"$ids")" "${last% }"
      return 0
    fi
    (( $(_now_ms) >= end )) && { printf '%s' "${last:-timeout}"; return 1; }
    if _deadline_exceeded; then printf 'deadline exceeded (%s)' "$last"; return 1; fi
    sleep 0.15
  done
}

py_get() { # <status_file> <dot.path>
  python3 "$DEMO_DIR/mem.py" get "$1" "$2" 2>/dev/null
}

fetch_status() { # <id> <outfile> [rpc_timeout_s]：raftctl --membership --json 落盘
  local id="$1" out="$2" tmo="${3:-4}"
  if ! timeout "$tmo" "$RAFTCTL" --endpoint "127.0.0.1:${RAFT_PORTS[$id]}" --auth-token "$TOKEN" \
    --membership --json >"$out" 2>/dev/null; then
    rm -f "$out"
    return 1
  fi
  [[ -s "$out" ]] || { rm -f "$out"; return 1; }
  return 0
}

wait_leader_id() { # <ids_csv> [timeout_s]：返回 leader id；leader 状态留在 status/leader.json
  local ids="$1" tmo="${2:-$STEP_TIMEOUT}" end i f
  end=$(( $(_now_ms) + tmo * 1000 ))
  while :; do
    for i in ${ids//,/ }; do
      f="$DEMO_DIR/status/probe-node$i.json"
      if fetch_status "$i" "$f" 3; then
        if [[ "$(py_get "$f" role)" == "2" ]]; then
          cp "$f" "$DEMO_DIR/status/leader.json"
          printf '%s' "$i"
          return 0
        fi
      fi
    done
    (( $(_now_ms) >= end )) && return 1
    if _deadline_exceeded; then return 1; fi
    sleep 0.15
  done
}

wait_single_leader() { # <ids_csv> [timeout_s]：同一轮采样恰好 1 个 leader，且其余节点 leader_id 指向它
  local ids="$1" tmo="${2:-$STEP_TIMEOUT}" end id f rc ok n lid role leader detail last=""
  end=$(( $(_now_ms) + tmo * 1000 ))
  while :; do
    ok=1
    n=0
    lid=""
    detail=""
    for id in ${ids//,/ }; do
      f="$DEMO_DIR/status/quorum-node$id.json"
      if ! fetch_status "$id" "$f" 3; then
        ok=0
        detail="${detail}node$id=unreachable "
        continue
      fi
      role="$(py_get "$f" role)"
      leader="$(py_get "$f" leader_id)"
      detail="${detail}node$id:role=${role:-?},leader=${leader:-?} "
      if [[ "$role" == "2" ]]; then
        n=$((n + 1))
        lid="$id"
      fi
    done
    [[ "$n" -eq 1 ]] || ok=0
    if [[ "$ok" -eq 1 ]]; then
      for id in ${ids//,/ }; do
        leader="$(py_get "$DEMO_DIR/status/quorum-node$id.json" leader_id)"
        [[ "$leader" == "$lid" ]] || ok=0
      done
    fi
    if [[ "$ok" -eq 1 ]]; then
      printf 'exactly 1 leader (node%s) and all nodes agree; %s' "$lid" "${detail% }"
      return 0
    fi
    last="$detail"
    (( $(_now_ms) >= end )) && { printf '%s' "${last:-timeout}"; return 1; }
    if _deadline_exceeded; then printf 'deadline exceeded (%s)' "$last"; return 1; fi
    sleep 0.15
  done
}

wait_stable_members() { # <ids_csv> <min_rev> <voters_csv> <learners_csv> [timeout_s]
  local ids="$1" min_rev="$2" voters="$3" learners="$4" tmo="${5:-$STEP_TIMEOUT}"
  local end id f all_ok detail last rc
  end=$(( $(_now_ms) + tmo * 1000 ))
  while :; do
    all_ok=1
    last=""
    for id in ${ids//,/ }; do
      f="$DEMO_DIR/status/stable-node$id.json"
      if ! fetch_status "$id" "$f" 3; then
        all_ok=0
        last="node$id unreachable"
        break
      fi
      rc=0
      detail="$(python3 "$DEMO_DIR/mem.py" stable "$f" "$min_rev" "$voters" "$learners" 2>&1)" || rc=$?
      if [[ "$rc" -ne 0 ]]; then
        all_ok=0
        last="node$id: $detail"
        break
      fi
      last="$detail"
    done
    if [[ "$all_ok" -eq 1 ]]; then
      printf '%s' "$last"
      return 0
    fi
    (( $(_now_ms) >= end )) && { printf '%s' "${last:-timeout}"; return 1; }
    if _deadline_exceeded; then printf 'deadline exceeded (%s)' "${last:-}"; return 1; fi
    sleep 0.15
  done
}

wait_peer_caught_up() { # <leader_ids_csv> <peer_id> <role voter|learner> [timeout_s]
  local ids="$1" peer="$2" role="$3" tmo="${4:-$STEP_TIMEOUT}"
  local end f rc detail last="no leader"
  end=$(( $(_now_ms) + tmo * 1000 ))
  while :; do
    if wait_leader_id "$ids" 1; then
      f="$DEMO_DIR/status/leader.json"
      rc=0
      detail="$(python3 "$DEMO_DIR/mem.py" peerzero "$f" "$peer" "$role" 2>&1)" || rc=$?
      if [[ "$rc" -eq 0 ]]; then
        printf '%s' "$detail"
        return 0
      fi
      last="$detail"
    fi
    (( $(_now_ms) >= end )) && { printf '%s' "$last"; return 1; }
    if _deadline_exceeded; then printf 'deadline exceeded (%s)' "$last"; return 1; fi
    sleep 0.15
  done
}

wait_learner_ready() { # <id> <min_rev> [timeout_s]：等 learner 自己的 applied==committed 且已入群
  local id="$1" min_rev="$2" tmo="${3:-$STEP_TIMEOUT}" end f rc detail last=""
  end=$(( $(_now_ms) + tmo * 1000 ))
  f="$DEMO_DIR/status/learner$id.json"
  while :; do
    if fetch_status "$id" "$f" 4; then
      rc=0
      detail="$(python3 "$DEMO_DIR/mem.py" learner "$f" "$id" "$min_rev" 2>&1)" || rc=$?
      if [[ "$rc" -eq 0 ]]; then
        printf '%s' "$detail"
        return 0
      fi
      last="$detail"
    else
      last="node$id membership status unreachable"
    fi
    (( $(_now_ms) >= end )) && { printf '%s' "$last"; return 1; }
    if _deadline_exceeded; then printf 'deadline exceeded (%s)' "$last"; return 1; fi
    sleep 0.15
  done
}

wait_node_retired() { # <id> [timeout_s]：等节点报告 retired=true 且不是 leader
  local id="$1" tmo="${2:-$STEP_TIMEOUT}" end f rc detail last="unreachable"
  end=$(( $(_now_ms) + tmo * 1000 ))
  f="$DEMO_DIR/status/node$id.json"
  while :; do
    if fetch_status "$id" "$f" 4; then
      rc=0
      detail="$(python3 "$DEMO_DIR/mem.py" retired "$f" 2>&1)" || rc=$?
      if [[ "$rc" -eq 0 ]]; then
        printf '%s' "$detail"
        return 0
      fi
      last="$detail"
    else
      last="node$id membership status unreachable"
    fi
    (( $(_now_ms) >= end )) && { printf '%s' "$last"; return 1; }
    if _deadline_exceeded; then printf 'deadline exceeded (%s)' "$last"; return 1; fi
    sleep 0.15
  done
}

start_phase_poller() { # <leader_id>：promote 期间后台采样 phase，写入 phases.txt
  local lid="$1"
  rm -f "$POLL_STOP"
  mkdir -p "$PHASE_POLL_DIR"
  (
    _p_tmp="$PHASE_POLL_DIR/latest.json"
    while [[ ! -f "$POLL_STOP" ]]; do
      if timeout 2 "$RAFTCTL" --endpoint "127.0.0.1:${RAFT_PORTS[$lid]}" --auth-token "$TOKEN" \
        --membership --json >"$_p_tmp" 2>/dev/null; then
        python3 "$DEMO_DIR/mem.py" phase "$_p_tmp" >>"$DEMO_DIR/phases.txt" 2>/dev/null || true
      fi
    done
  ) &
  POLLER_PID=$!
  ALL_PIDS+=("$POLLER_PID")
  return 0
}

# ── SQL 工具（--ports 始终传完整 6 个 raft 端口，leader 落在新节点也能路由）─────
sql_all() { # <statement>
  timeout 20 "$SQLCLIENT" --ports "$SQL_PORTS" --auth-token "$TOKEN" --sql "$1"
}

sql_scalar() { # <statement> -> 第一行去空白（最后一行的 OK 不是结果）
  timeout 8 "$SQLCLIENT" --ports "$SQL_PORTS" --auth-token "$TOKEN" --sql "$1" 2>/dev/null |
    sed -n '1p' | tr -d '[:space:]'
}

sql_scalar_retry() { # <statement> [tries=30]；只重试只读查询，绝不重放写
  local stmt="$1" tries="${2:-30}" v="" i
  for i in $(seq 1 "$tries"); do
    v="$(sql_scalar "$stmt")"
    if [[ -n "$v" && "$v" != ERROR:* ]]; then
      printf '%s' "$v"
      return 0
    fi
    if _deadline_exceeded; then break; fi
    sleep 0.15
  done
  printf '%s' "$v"
  return 1
}

csv_contains() { # <csv> <item>
  local IFS=, x
  for x in $1; do
    [[ "$x" == "$2" ]] && return 0
  done
  return 1
}

# ── 幕 1：启动 3 个 voter ───────────────────────────────────────────────────
act1_start_cluster() {
  step_begin 1 start_cluster "启动 3 个 voter（--membership --peers）"
  act "启动 3 个真实 bustub-replica（ids=0,1,2，--membership --peers ${PEERS_INITIAL}，metrics=${METRICS_PORTS[0]},${METRICS_PORTS[1]},${METRICS_PORTS[2]}）"
  local i rc=0 detail lid lp
  for i in 0 1 2; do _spawn_node "$i" voter; done
  obs "node_pids" "node0=${NODE_PIDS[0]} node1=${NODE_PIDS[1]} node2=${NODE_PIDS[2]}"
  detail="$(wait_all_readyz "0,1,2" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "readyz_3_of_3" "$rc" "$detail"
  obs "readyz" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    for i in 0 1 2; do
      _out "  node$i 日志尾部:"
      tail -15 "$DEMO_DIR/node$i/node.log" >&2 || true
    done
    fatal "3 个 voter 未在超时内全部 /readyz=200: $(_sanitize "$detail")"
    return 1
  fi
  rc=0
  lid="$(wait_leader_id "0,1,2" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_elected" "$rc" "node${lid:-?}"; then
    fatal "${STEP_TIMEOUT}s 内没有选出 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  assert_match "leader_id_in_initial_voters" "^(0|1|2)$" "$lid"
  assert_eq "membership_enabled_leader" "true" "$(py_get "$lp" membership_enabled)"
  rc=0
  detail="$(wait_stable_members "0,1,2" 1 "0,1,2" "" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "initial_stable_simple_all_3" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "初始 3 节点未稳定到 simple voters=[0,1,2]: $(_sanitize "$detail")"
    return 1
  fi
  rc=0
  detail="$(wait_single_leader "0,1,2" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "unique_leader_3_nodes_agree" "$rc" "$detail"
  obs "unique_leader" "$detail"
  rc=0
  lid="$(wait_leader_id "0,1,2" "$STEP_TIMEOUT")" || rc=$?
  if [[ "$rc" -eq 0 ]]; then fetch_status "$lid" "$lp" 5 || true; fi
  assert_eq "initial_phase_simple" "simple" "$(py_get "$lp" phase)"
  assert_eq "initial_latest_voters_012" "0,1,2" "$(py_get "$lp" latest.voters)"
  assert_eq "initial_committed_voters_012" "0,1,2" "$(py_get "$lp" committed.voters)"
  assert_eq "initial_applied_voters_012" "0,1,2" "$(py_get "$lp" applied.voters)"
  assert_eq "initial_committed_learners_empty" "" "$(py_get "$lp" committed.learners)"
  assert_eq "initial_no_pending_config" "false" "$(py_get "$lp" has_pending_config)"
  INITIAL_REV="$(py_get "$lp" committed.revision)"
  obs "leader" "node$lid term=$(py_get "$lp" term) revision=${INITIAL_REV:-?} (stable simple)"
  obs "initial_config" "latest=committed=applied: voters=[0,1,2] learners=[] revision=${INITIAL_REV:-?}"
  return 0
}

# ── 幕 2：SQL 写入 + 快照 + 尾部写 ─────────────────────────────────────────
act2_sql_snapshot_tail() {
  step_begin 2 sql_snapshot_tail "SQL 写入 + 快照 + 尾部写"
  act "CREATE TABLE t(id INT, v INT) → INSERT 5 行 → leader 执行 raftctl --snapshot（带 CONFIG 的 v2 快照）→ 再 INSERT 3 行 → COUNT/SUM"
  local lid lp rc=0 out pair n=0 tail_ok=0 c s snap_out snap_rc
  rc=0
  lid="$(wait_leader_id "0,1,2" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_before_sql" "$rc" "node${lid:-?}"; then
    fatal "SQL 写入前找不到 leader"
    return 1
  fi
  out="$(sql_all "CREATE TABLE t(id INT, v INT);" 2>&1)"
  rc=$?
  assert_ok "create_table_rc" "$rc"
  assert_contains "create_table_ok" "$out" "OK"
  if [[ "$rc" -ne 0 ]]; then
    fatal "CREATE TABLE 失败: $(_sanitize "$out")"
    return 1
  fi
  for pair in "1,10" "2,20" "3,30" "4,40" "5,50"; do
    if sql_all "INSERT INTO t VALUES ($pair);" >/dev/null 2>&1; then n=$((n + 1)); fi
  done
  assert_eq "initial_inserts_5_ok" "5" "$n"
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  assert_eq "initial_count_5" "5" "$c"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "initial_sum_150" "150" "$s"
  rc=0
  lid="$(wait_leader_id "0,1,2" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_before_snapshot" "$rc" "node${lid:-?}"; then
    fatal "快照前找不到 leader"
    return 1
  fi
  snap_out="$(timeout $((STEP_TIMEOUT + 8)) "$RAFTCTL" --endpoint "127.0.0.1:${RAFT_PORTS[$lid]}" \
    --auth-token "$TOKEN" --snapshot 2>&1)"
  snap_rc=$?
  assert_ok "snapshot_rc_0" "$snap_rc"
  assert_contains "snapshot_reports_index" "$snap_out" "snapshot index="
  SNAP_INDEX="$(sed -n 's/.*snapshot index=\([0-9][0-9]*\).*/\1/p' <<<"$snap_out" | head -1)"
  assert_match "snapshot_index_recorded" "^[0-9]+$" "${SNAP_INDEX:-}"
  if [[ "$snap_rc" -ne 0 || -z "$SNAP_INDEX" ]]; then
    fatal "leader 快照失败: $(_sanitize "$snap_out")"
    return 1
  fi
  for pair in "6,60" "7,70" "8,80"; do
    if sql_all "INSERT INTO t VALUES ($pair);" >/dev/null 2>&1; then tail_ok=$((tail_ok + 1)); fi
  done
  assert_eq "tail_inserts_3_ok" "3" "$tail_ok"
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "after_tail_count_8" "8" "$c"
  assert_eq "after_tail_sum_360" "360" "$s"
  obs "snapshot" "leader=node$lid index=$SNAP_INDEX ($(_sanitize "$snap_out"))"
  obs "rows" "5 rows before snapshot + 3 tail rows after snapshot: COUNT=$c SUM=$s"
  return 0
}

# ── 幕 3：空盘 learner 3、4 --join 入群追平 ─────────────────────────────────
act3_learners_join() {
  step_begin 3 learners_join "空盘 learner 3、4 --join 入群并追平"
  act "空盘节点 3 --join <leader>（不带 --peers）→ 等 learners=[3] 且 lag=0 → 空盘节点 4 --join → 等 learners=[3,4] 且 lag=0；voters 仍 [0,1,2]"
  local lid lp rc=0 detail f c s rev_before snap_idx log_idx seed snap3 snap4 snap_ok=0
  rc=0
  lid="$(wait_leader_id "0,1,2" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_before_join" "$rc" "node${lid:-?}"; then
    fatal "join 前找不到 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  rev_before="$(py_get "$lp" committed.revision)"
  seed="${RAFT_PORTS[$lid]}"
  obs "join3_seed" "127.0.0.1:$seed (leader node$lid)"
  _spawn_node 3 join "$seed"
  rc=0
  detail="$(wait_stable_members "0,1,2,3" "$((rev_before + 1))" "0,1,2" "3" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner3_join_stable_simple" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "learner 3 未在超时内追平入群: $(_sanitize "$detail")"
    return 1
  fi
  rc=0
  lid="$(wait_leader_id "0,1,2,3" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_after_join3" "$rc" "node${lid:-?}"; then
    fatal "learner 3 入群后找不到 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  assert_eq "learner3_listed_in_committed_learners" "3" "$(py_get "$lp" committed.learners)"
  assert_eq "learner3_join_voters_still_012" "0,1,2" "$(py_get "$lp" committed.voters)"
  REV_JOIN3="$(py_get "$lp" committed.revision)"
  rc=0
  detail="$(wait_peer_caught_up "0,1,2,3" 3 learner "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner3_leader_view_lag_zero" "$rc" "$detail"
  rc=0
  detail="$(wait_learner_ready 3 "$((rev_before + 1))" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner3_applied_config_committed" "$rc" "$detail"
  f="$DEMO_DIR/status/learner3.json"
  assert_ge "revision_after_learner3_ge_initial_plus_1" "${REV_JOIN3:-0}" "$((INITIAL_REV + 1))"
  snap_idx="$(py_get "$f" snapshot_index)"
  log_idx="$(py_get "$f" log_last_index)"
  assert_ge "learner3_log_tail_after_snapshot" "${log_idx:-0}" "$(( ${SNAP_INDEX:-0} + 1 ))"
  obs "learner3" "rev=${REV_JOIN3:-?} $(_sanitize "$detail") (leader snapshot index=$SNAP_INDEX)"
  _spawn_node 4 join "${RAFT_PORTS[$lid]}"
  rc=0
  detail="$(wait_stable_members "0,1,2,4" "$((REV_JOIN3 + 1))" "0,1,2" "3,4" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner4_join_stable_simple" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "learner 4 未在超时内追平入群: $(_sanitize "$detail")"
    return 1
  fi
  rc=0
  lid="$(wait_leader_id "0,1,2,3,4" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_after_join4" "$rc" "node${lid:-?}"; then
    fatal "learner 4 入群后找不到 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  assert_eq "learners_3_4_listed_in_committed" "3,4" "$(py_get "$lp" committed.learners)"
  assert_eq "learners_not_counted_as_voters" "0,1,2" "$(py_get "$lp" committed.voters)"
  assert_eq "learners_phase_still_simple" "simple" "$(py_get "$lp" phase)"
  REV_JOIN4="$(py_get "$lp" committed.revision)"
  rc=0
  detail="$(wait_peer_caught_up "0,1,2,3,4" 3 learner "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner3_still_lag_zero_after_learner4" "$rc" "$detail"
  rc=0
  detail="$(wait_peer_caught_up "0,1,2,3,4" 4 learner "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner4_leader_view_lag_zero" "$rc" "$detail"
  rc=0
  detail="$(wait_learner_ready 4 "$((REV_JOIN3 + 1))" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner4_applied_config_committed" "$rc" "$detail"
  f="$DEMO_DIR/status/learner4.json"
  snap_idx="$(py_get "$f" snapshot_index)"
  log_idx="$(py_get "$f" log_last_index)"
  assert_ge "learner4_log_tail_after_snapshot" "${log_idx:-0}" "$(( ${SNAP_INDEX:-0} + 1 ))"
  # CONFIG 快照 + 日志尾证据：step 2 的快照在当时的 leader 上；若之后 leader 切换，新 leader 可能
  # 没有本地快照，后加入的 learner 走普通日志追平也是合法路径。因此只断言“至少一个 learner 安装了
  # 该 leader 快照且两个 learner 的日志都覆盖快照之后的尾部”，并记录各自 snapshot_index。
  snap3="$(py_get "$DEMO_DIR/status/learner3.json" snapshot_index)"
  snap4="$snap_idx"
  [[ "$snap3" =~ ^[0-9]+$ ]] || snap3=0
  [[ "$snap4" =~ ^[0-9]+$ ]] || snap4=0
  if [[ "$snap3" -ge "${SNAP_INDEX:-0}" || "$snap4" -ge "${SNAP_INDEX:-0}" ]]; then snap_ok=1; fi
  assert_eq "at_least_one_learner_installed_conflight_snapshot" "1" "$snap_ok"
  obs "snapshot_catchup" "leader snapshot index=${SNAP_INDEX:-?}; learner3 snapshot_index=$snap3 log_last=$(py_get "$DEMO_DIR/status/learner3.json" log_last_index); learner4 snapshot_index=$snap4 log_last=$log_idx; at_least_one_snapshot_installed=$snap_ok"
  assert_ge "revision_after_learner4_ge_learner3_plus_1" "${REV_JOIN4:-0}" "$((REV_JOIN3 + 1))"
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "rows_unchanged_after_learners_count_8" "8" "$c"
  assert_eq "rows_unchanged_after_learners_sum_360" "360" "$s"
  obs "learners" "learner3_join rev=${REV_JOIN3:-?} snap=$(py_get "$DEMO_DIR/status/learner3.json" snapshot_index) log=$(py_get "$DEMO_DIR/status/learner3.json" log_last_index); learner4_join rev=${REV_JOIN4:-?} snap=$snap_idx log=$log_idx"
  obs "quorum" "voters=[0,1,2] learners=[3,4] (learner 只追平不计票); SQL via 6-port client COUNT=$c SUM=$s"
  return 0
}

# ── 幕 4：promote 3,4 → joint → C_new ──────────────────────────────────────
act4_promote() {
  step_begin 4 promote "promote 3,4：joint → C_new（5 voters）"
  act "leader 执行 raftctl --promote 3,4 --wait-change --timeout-ms $((STEP_TIMEOUT * 1000))；后台轮询 --membership --json 记录 phase（窗口短，不硬断言必采到 joint）"
  local lid lp rc=0 detail prom_out prom_rc rev_before rev_commit phases samples c s t0 elapsed
  rc=0
  lid="$(wait_leader_id "0,1,2,3,4" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_before_promote" "$rc" "node${lid:-?}"; then
    fatal "promote 前找不到 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  rev_before="$(py_get "$lp" committed.revision)"
  python3 "$DEMO_DIR/mem.py" phase "$lp" >>"$DEMO_DIR/phases.txt" 2>/dev/null || true
  obs "promote_before" "leader=node$lid revision=${rev_before:-?} phase=$(py_get "$lp" phase)"
  start_phase_poller "$lid"
  t0=$(_now_ms)
  prom_out="$(timeout $((STEP_TIMEOUT + 8)) "$RAFTCTL" --endpoint "127.0.0.1:${RAFT_PORTS[$lid]}" \
    --auth-token "$TOKEN" --promote "3,4" --wait-change --timeout-ms $((STEP_TIMEOUT * 1000)) 2>&1)"
  prom_rc=$?
  elapsed=$(( $(_now_ms) - t0 ))
  stop_phase_poller
  obs "promote_command" "$(_sanitize "$prom_out") (rc=$prom_rc elapsed=${elapsed}ms)"
  assert_ok "promote_rc_0" "$prom_rc"
  assert_contains "promote_ok_ids_3_4" "$prom_out" "promote ok ids=3,4"
  assert_contains "promote_committed_revision_line" "$prom_out" "change committed revision="
  if [[ "$prom_rc" -ne 0 ]]; then
    fatal "promote 3,4 失败: $(_sanitize "$prom_out")"
    return 1
  fi
  rc=0
  detail="$(wait_stable_members "0,1,2,3,4" "$((rev_before + 2))" "0,1,2,3,4" "" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "promote_stable_simple_all_5" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "promote 后 5 节点未稳定到 simple voters=[0,1,2,3,4]: $(_sanitize "$detail")"
    return 1
  fi
  rc=0
  lid="$(wait_leader_id "0,1,2,3,4" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_after_promote" "$rc" "node${lid:-?}"; then
    fatal "promote 后找不到 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  assert_eq "promote_phase_simple" "simple" "$(py_get "$lp" phase)"
  assert_eq "promote_latest_voters_01234" "0,1,2,3,4" "$(py_get "$lp" latest.voters)"
  assert_eq "promote_committed_voters_01234" "0,1,2,3,4" "$(py_get "$lp" committed.voters)"
  assert_eq "promote_applied_voters_01234" "0,1,2,3,4" "$(py_get "$lp" applied.voters)"
  assert_eq "promote_latest_learners_empty" "" "$(py_get "$lp" latest.learners)"
  assert_eq "promote_committed_learners_empty" "" "$(py_get "$lp" committed.learners)"
  assert_eq "promote_applied_learners_empty" "" "$(py_get "$lp" applied.learners)"
  assert_eq "promote_no_pending_config" "false" "$(py_get "$lp" has_pending_config)"
  REV_PROMOTE="$(py_get "$lp" committed.revision)"
  assert_ge "promote_revision_ge_before_plus_2" "${REV_PROMOTE:-0}" "$((rev_before + 2))"
  rev_commit="$(sed -n 's/.*change committed revision=\([0-9][0-9]*\).*/\1/p' <<<"$prom_out" | tail -1)"
  assert_eq "promote_committed_revision_matches_state" "${rev_commit:-missing}" "$REV_PROMOTE"
  phases="$(awk -F'\t' 'NF && !seen[$1]++ {printf "%s%s", sep, $1; sep=","}' "$DEMO_DIR/phases.txt" 2>/dev/null || true)"
  samples="$(wc -l <"$DEMO_DIR/phases.txt" 2>/dev/null | tr -d ' ' || true)"
  assert_contains "promote_phase_presample_recorded" "${phases:-}" "simple"
  obs "phases_observed" "${phases:-none} (samples=${samples:-0}; joint 窗口短时允许未采到，不做硬断言)"
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "promote_rows_count_8" "8" "$c"
  assert_eq "promote_rows_sum_360" "360" "$s"
  obs "promote_after" "revision ${rev_before:-?} -> ${REV_PROMOTE:-?} in ${elapsed}ms; voters=[0,1,2,3,4] learners=[]; rows COUNT=$c SUM=$s"
  return 0
}

# ── 幕 5：故障切换 + remove 3,4（5→3）──────────────────────────────────────
act5_failover_and_shrink() {
  step_begin 5 failover_shrink "故障切换 + remove 3,4（5→3）"
  act "kill -9 当前 leader → 其余多数派选主 → SQL 查询 → 被 kill 节点从盘重启（不带 --peers/--join）追平 → --remove 3,4 回到 3 voters"
  local lid lp others rc=0 detail old_leader old_term new_leader new_term
  local rev_before_remove rm_out rm_rc rm_rev t0 elapsed c s i pre_snap_out pre_snap_rc
  rc=0
  lid="$(wait_leader_id "0,1,2,3,4" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_before_failover" "$rc" "node${lid:-?}"; then
    fatal "failover 前找不到 leader"
    return 1
  fi
  old_leader="$lid"
  lp="$DEMO_DIR/status/leader.json"
  old_term="$(py_get "$lp" term)"
  obs "kill_target" "current leader=node$old_leader term=${old_term:-?}"
  # kill 前在当前 leader 上打一份带最新 CONFIG 的快照：既演示“快照压缩 → kill -9 → 盘上恢复”，
  # 也避免依赖空快照目录的纯 WAL 尾恢复路径（leader 若在 step 2 后切换过，新 leader 本地没有旧快照）。
  pre_snap_out="$(timeout $((STEP_TIMEOUT + 8)) "$RAFTCTL" --endpoint "127.0.0.1:${RAFT_PORTS[$old_leader]}" \
    --auth-token "$TOKEN" --snapshot 2>&1)"
  pre_snap_rc=$?
  assert_ok "pre_failover_snapshot_rc_0" "$pre_snap_rc"
  assert_contains "pre_failover_snapshot_reports_index" "$pre_snap_out" "snapshot index="
  obs "pre_failover_snapshot" "$(_sanitize "$pre_snap_out") (node$old_leader 上打带 CONFIG 的快照后 kill -9)"
  if [[ "$pre_snap_rc" -ne 0 ]]; then
    fatal "kill 前 leader 快照失败: $(_sanitize "$pre_snap_out")"
    return 1
  fi
  kill_node9 "$old_leader" || true
  sleep 0.2
  assert_eq "alive_voters_4_of_5_after_kill9" "4" "$(alive_count "0,1,2,3,4")"
  others="$(for i in 0 1 2 3 4; do [[ "$i" != "$old_leader" ]] && printf '%s\n' "$i"; done | paste -sd, -)"
  rc=0
  new_leader="$(wait_leader_id "$others" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "failover_new_leader_elected" "$rc" "old_leader=node$old_leader killed; candidates=$others"; then
    for i in ${others//,/ }; do
      _out "  node$i 日志尾部:"
      tail -10 "$DEMO_DIR/node$i/node.log" >&2 || true
    done
    fatal "kill leader 后 ${STEP_TIMEOUT}s 内没有新 leader"
    return 1
  fi
  assert_ne "failover_new_leader_differs_from_killed" "$old_leader" "$new_leader"
  lp="$DEMO_DIR/status/leader.json"
  new_term="$(py_get "$lp" term)"
  assert_ge "failover_term_increased" "${new_term:-0}" "$((old_term + 1))"
  obs "failover_leader" "new leader=node$new_leader term=$new_term (old node$old_leader term=$old_term)"
  rc=0
  detail="$(wait_stable_members "$others" "${REV_PROMOTE:-0}" "0,1,2,3,4" "" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "failover_survivors_stable_simple" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "kill leader 后其余 4 个 voter 未稳定到 simple: $(_sanitize "$detail")"
    return 1
  fi
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "failover_rows_count_8" "8" "$c"
  assert_eq "failover_rows_sum_360" "360" "$s"
  obs "restart_mode" "node$old_leader restart from disk (--membership, no --peers/--join)"
  _spawn_node "$old_leader" restart
  wait_readyz "${METRICS_PORTS[$old_leader]}" $((STEP_TIMEOUT * 5))
  local ready_rc=$?
  assert_ok "restarted_ex_leader_readyz" "$ready_rc"
  rc=0
  detail="$(wait_stable_members "0,1,2,3,4" "${REV_PROMOTE:-0}" "0,1,2,3,4" "" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "restarted_ex_leader_rejoined_stable" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "重启后的旧 leader 未在超时内追平: $(_sanitize "$detail")"
    return 1
  fi
  rc=0
  detail="$(wait_peer_caught_up "0,1,2,3,4" "$old_leader" voter "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "restarted_ex_leader_leader_view_lag_zero" "$rc" "$detail"
  rc=0
  lid="$(wait_leader_id "0,1,2,3,4" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_before_remove" "$rc" "node${lid:-?}"; then
    fatal "remove 前找不到 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  rev_before_remove="$(py_get "$lp" committed.revision)"
  t0=$(_now_ms)
  rm_out="$(timeout $((STEP_TIMEOUT + 8)) "$RAFTCTL" --endpoint "127.0.0.1:${RAFT_PORTS[$lid]}" \
    --auth-token "$TOKEN" --remove "3,4" --wait-change --timeout-ms $((STEP_TIMEOUT * 1000)) 2>&1)"
  rm_rc=$?
  elapsed=$(( $(_now_ms) - t0 ))
  obs "remove_command" "$(_sanitize "$rm_out") (rc=$rm_rc elapsed=${elapsed}ms; issued at node$lid)"
  assert_ok "remove_rc_0" "$rm_rc"
  assert_contains "remove_ok_ids_3_4" "$rm_out" "remove ok ids=3,4"
  assert_contains "remove_committed_revision_line" "$rm_out" "change committed revision="
  if [[ "$rm_rc" -ne 0 ]]; then
    fatal "remove 3,4 失败: $(_sanitize "$rm_out")"
    return 1
  fi
  rc=0
  detail="$(wait_stable_members "0,1,2" "$((rev_before_remove + 2))" "0,1,2" "" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "remove_stable_simple_3_voters" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "remove 后 [0,1,2] 未稳定到 simple: $(_sanitize "$detail")"
    return 1
  fi
  rc=0
  lid="$(wait_leader_id "0,1,2" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "post_remove_leader_in_012" "$rc" "node${lid:-?}"; then
    fatal "remove 后 [0,1,2] 中没有 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  assert_eq "remove_phase_simple" "simple" "$(py_get "$lp" phase)"
  assert_eq "remove_latest_voters_012" "0,1,2" "$(py_get "$lp" latest.voters)"
  assert_eq "remove_committed_voters_012" "0,1,2" "$(py_get "$lp" committed.voters)"
  assert_eq "remove_applied_voters_012" "0,1,2" "$(py_get "$lp" applied.voters)"
  assert_eq "remove_committed_learners_empty" "" "$(py_get "$lp" committed.learners)"
  assert_eq "remove_no_pending_config" "false" "$(py_get "$lp" has_pending_config)"
  REV_REMOVE="$(py_get "$lp" committed.revision)"
  assert_ge "remove_revision_ge_before_plus_2" "${REV_REMOVE:-0}" "$((rev_before_remove + 2))"
  rm_rev="$(sed -n 's/.*change committed revision=\([0-9][0-9]*\).*/\1/p' <<<"$rm_out" | tail -1)"
  assert_eq "remove_committed_revision_matches_state" "${rm_rev:-missing}" "$REV_REMOVE"
  # 被移除的 learner 3,4 不再参与集群；停止其进程（清理挂起）
  stop_node 3
  stop_node 4
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "rows_after_remove_count_8" "8" "$c"
  assert_eq "rows_after_remove_sum_360" "360" "$s"
  obs "remove_after" "5 voters -> 3 voters [0,1,2]; revision ${REV_PROMOTE:-?} -> ${REV_REMOVE:-?} in ${elapsed}ms; nodes 3,4 stopped; rows COUNT=$c SUM=$s"
  return 0
}

# ── 幕 6：replace 当前 leader=5 → 旧 leader retired ────────────────────────
act6_replace_leader_retire() {
  step_begin 6 replace_retire "replace 当前 leader=5 → 旧 leader retired"
  act "空盘 learner 5 --join → 追平 → --replace <当前 leader>=5 → 旧 leader retired（SQL 不被接受）→ 旧 leader 从盘重启仍 retired → 新 3 voters 继续读写 → 收尾无残留"
  local lid lp seed rc=0 detail old_leader old_port rev_before_join rev_before_replace
  local expected_voters rp_out rp_rc rp_rev t0 elapsed c s ins_out ins_rc
  local w_out w_rc fr_out fr_rc excl=0 f proc_count listen_count phases write_probe_pid
  rc=0
  lid="$(wait_leader_id "0,1,2" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_before_join5" "$rc" "node${lid:-?}"; then
    fatal "learner 5 join 前找不到 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  rev_before_join="$(py_get "$lp" committed.revision)"
  seed="${RAFT_PORTS[$lid]}"
  obs "join5_seed" "127.0.0.1:$seed (leader node$lid)"
  _spawn_node 5 join "$seed"
  rc=0
  detail="$(wait_stable_members "0,1,2,5" "$((rev_before_join + 1))" "0,1,2" "5" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner5_join_stable_simple" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "learner 5 未在超时内追平入群: $(_sanitize "$detail")"
    return 1
  fi
  rc=0
  lid="$(wait_leader_id "0,1,2,5" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "leader_available_after_join5" "$rc" "node${lid:-?}"; then
    fatal "learner 5 入群后找不到 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  assert_eq "learner5_listed_in_committed_learners" "5" "$(py_get "$lp" committed.learners)"
  assert_eq "learner5_not_counted_as_voter_yet" "0,1,2" "$(py_get "$lp" committed.voters)"
  REV_JOIN5="$(py_get "$lp" committed.revision)"
  rc=0
  detail="$(wait_peer_caught_up "0,1,2,5" 5 learner "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner5_leader_view_lag_zero" "$rc" "$detail"
  rc=0
  detail="$(wait_learner_ready 5 "$((rev_before_join + 1))" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "learner5_applied_config_committed" "$rc" "$detail"
  assert_ge "revision_after_learner5_ge_before_plus_1" "${REV_JOIN5:-0}" "$((rev_before_join + 1))"
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "rows_before_replace_count_8" "8" "$c"
  assert_eq "rows_before_replace_sum_360" "360" "$s"
  # replace 当前 leader=5
  old_leader="$lid"
  old_port="${RAFT_PORTS[$old_leader]}"
  OLD_LEADER_ID="$old_leader"
  rev_before_replace="$REV_JOIN5"
  expected_voters="$(python3 -c 'import sys; old=int(sys.argv[1]); print(",".join(str(x) for x in sorted(i for i in [0,1,2,5] if i != old)))' "$old_leader")"
  t0=$(_now_ms)
  rp_out="$(timeout $((STEP_TIMEOUT + 8)) "$RAFTCTL" --endpoint "127.0.0.1:${old_port}" \
    --auth-token "$TOKEN" --replace "${old_leader}=5" --wait-change --timeout-ms $((STEP_TIMEOUT * 1000)) 2>&1)"
  rp_rc=$?
  elapsed=$(( $(_now_ms) - t0 ))
  obs "replace_command" "$(_sanitize "$rp_out") (rc=$rp_rc elapsed=${elapsed}ms; pairs=${old_leader}=5)"
  assert_ok "replace_rc_0" "$rp_rc"
  assert_contains "replace_ok_pairs" "$rp_out" "replace ok pairs=${old_leader}=5"
  assert_contains "replace_committed_revision_line" "$rp_out" "change committed revision="
  if [[ "$rp_rc" -ne 0 ]]; then
    fatal "replace ${old_leader}=5 失败: $(_sanitize "$rp_out")"
    return 1
  fi
  rc=0
  detail="$(wait_stable_members "$expected_voters" "$((rev_before_replace + 2))" "$expected_voters" "" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "replace_stable_simple_new_3_voters" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "replace 后新 3 voters [$expected_voters] 未稳定到 simple: $(_sanitize "$detail")"
    return 1
  fi
  rc=0
  lid="$(wait_leader_id "$expected_voters" "$STEP_TIMEOUT")" || rc=$?
  if ! assert_ok_detail "new_leader_elected_among_new_3_voters" "$rc" "expected=$expected_voters"; then
    fatal "replace 后新配置中找不到 leader"
    return 1
  fi
  lp="$DEMO_DIR/status/leader.json"
  assert_ne "new_leader_differs_from_old_leader" "$old_leader" "$lid"
  assert_eq "replace_phase_simple" "simple" "$(py_get "$lp" phase)"
  assert_eq "replace_latest_voters_expected" "$expected_voters" "$(py_get "$lp" latest.voters)"
  assert_eq "replace_committed_voters_expected" "$expected_voters" "$(py_get "$lp" committed.voters)"
  assert_eq "replace_applied_voters_expected" "$expected_voters" "$(py_get "$lp" applied.voters)"
  assert_eq "replace_latest_learners_empty" "" "$(py_get "$lp" latest.learners)"
  assert_eq "replace_committed_learners_empty" "" "$(py_get "$lp" committed.learners)"
  assert_eq "replace_applied_learners_empty" "" "$(py_get "$lp" applied.learners)"
  assert_eq "replace_no_pending_config" "false" "$(py_get "$lp" has_pending_config)"
  REV_REPLACE="$(py_get "$lp" committed.revision)"
  FINAL_REV="$REV_REPLACE"
  FINAL_VOTERS_CSV="$expected_voters"
  FINAL_LEARNERS_CSV=""
  REPLACED_BY="5"
  assert_ge "replace_revision_ge_before_plus_2" "${REV_REPLACE:-0}" "$((rev_before_replace + 2))"
  rp_rev="$(sed -n 's/.*change committed revision=\([0-9][0-9]*\).*/\1/p' <<<"$rp_out" | tail -1)"
  assert_eq "replace_committed_revision_matches_state" "${rp_rev:-missing}" "$REV_REPLACE"
  if csv_contains "$(py_get "$lp" committed.voters)" "5"; then excl=0; else excl=1; fi
  assert_eq "final_voters_include_5" "0" "$excl"
  if csv_contains "$(py_get "$lp" committed.voters)" "$old_leader"; then excl=1; else excl=0; fi
  assert_eq "final_voters_exclude_old_leader" "0" "$excl"
  # 旧 leader 进入 retired
  rc=0
  detail="$(wait_node_retired "$old_leader" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "old_leader_reports_retired" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "旧 leader node$old_leader 未进入 retired: $(_sanitize "$detail")"
    return 1
  fi
  # 旧 leader 的 SQL 请求：
  #   服务端 HandleSql 对 retired 返回 not_leader + not_member；bustub-sql-client 对 not_leader 会
  #   在 15s 内重试其它端口（本处端口表只有旧 leader 端口），这里用 timeout 2s 截断客户端；
  #   客户端 --read-follower 路径会在约 5s 内直接打印 ERROR: cannot obtain read_index 并 rc=1。
  #   写探测放后台与 follower-read 并行，稍后通过新集群的 COUNT/SUM 未变化（99,990 没有落盘）
  #   进一步证明写未被接受。
  (
    timeout 2 "$SQLCLIENT" --ports "$old_port" --auth-token "$TOKEN" \
      --sql "INSERT INTO t VALUES (99, 990);" >"$DEMO_DIR/retired-write.out" 2>&1
    echo $? >"$DEMO_DIR/retired-write.rc"
  ) &
  write_probe_pid=$!
  ALL_PIDS+=("$write_probe_pid")
  fr_out="$(timeout 8 "$SQLCLIENT" --ports "$old_port" --auth-token "$TOKEN" --read-follower \
    --sql "SELECT COUNT(*) FROM t;" 2>&1)"
  fr_rc=$?
  wait "$write_probe_pid" 2>/dev/null || true
  w_rc="$(cat "$DEMO_DIR/retired-write.rc" 2>/dev/null || echo 1)"
  w_out="$(cat "$DEMO_DIR/retired-write.out" 2>/dev/null || true)"
  obs "retired_sql_write" "rc=$w_rc stdout=[$(_sanitize "$w_out")] (client cut at 2s; server not_leader+not_member never acknowledged)"
  assert_ne "retired_sql_write_not_accepted_rc_nonzero" "0" "$w_rc"
  obs "retired_sql_follower_read" "rc=$fr_rc stdout=[$(_sanitize "$fr_out")]"
  assert_ne "retired_sql_follower_read_rejected_rc_nonzero" "0" "$fr_rc"
  assert_contains "retired_sql_follower_read_error" "$fr_out" "ERROR:"
  # 新 3 voters 继续服务：数据仍在 + 写入成功
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "post_replace_rows_count_8" "8" "$c"
  assert_eq "post_replace_rows_sum_360" "360" "$s"
  ins_out="$(sql_all "INSERT INTO t VALUES (9, 90);" 2>&1)"
  ins_rc=$?
  assert_ok "post_replace_insert_rc" "$ins_rc"
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "post_replace_insert_count_9" "9" "$c"
  assert_eq "post_replace_insert_sum_450" "450" "$s"
  # 旧 leader 从盘重启（不带 --peers/--join）：仍 retired、不服务
  kill_node9 "$old_leader" || true
  sleep 0.2
  obs "restart_retired" "node$old_leader restart from disk (--membership, no --peers/--join); /readyz 为 503（无 leader）属预期"
  _spawn_node "$old_leader" restart
  rc=0
  detail="$(wait_node_retired "$old_leader" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "restarted_old_leader_reports_retired" "$rc" "$detail"
  if [[ "$rc" -ne 0 ]]; then
    fatal "重启后的旧 leader 未报告 retired: $(_sanitize "$detail")"
    return 1
  fi
  sleep 0.6
  f="$DEMO_DIR/status/retired-node$old_leader.json"
  rc=0
  fetch_status "$old_leader" "$f" 5 || rc=$?
  if [[ "$rc" -eq 0 ]]; then
    rc=0
    detail="$(python3 "$DEMO_DIR/mem.py" retired "$f" 2>&1)" || rc=$?
  else
    detail="node$old_leader membership status unreachable"
  fi
  assert_ok_detail "restarted_old_leader_stays_retired" "$rc" "$detail"
  assert_eq "restarted_old_leader_latest_voters_expected" "$expected_voters" "$(py_get "$f" latest.voters)"
  (
    timeout 2 "$SQLCLIENT" --ports "$old_port" --auth-token "$TOKEN" \
      --sql "INSERT INTO t VALUES (99, 990);" >"$DEMO_DIR/restarted-write.out" 2>&1
    echo $? >"$DEMO_DIR/restarted-write.rc"
  ) &
  write_probe_pid=$!
  ALL_PIDS+=("$write_probe_pid")
  rc=0
  lid="$(wait_leader_id "$expected_voters" "$STEP_TIMEOUT")" || rc=$?
  assert_ok_detail "cluster_leader_alive_after_retired_restart" "$rc" "node${lid:-?}"
  c="$(sql_scalar_retry "SELECT COUNT(*) FROM t;")"
  s="$(sql_scalar_retry "SELECT SUM(v) FROM t;")"
  assert_eq "final_rows_count_9" "9" "$c"
  assert_eq "final_rows_sum_450" "450" "$s"
  wait "$write_probe_pid" 2>/dev/null || true
  w_rc="$(cat "$DEMO_DIR/restarted-write.rc" 2>/dev/null || echo 1)"
  w_out="$(cat "$DEMO_DIR/restarted-write.out" 2>/dev/null || true)"
  obs "restarted_retired_sql_write" "rc=$w_rc stdout=[$(_sanitize "$w_out")] (cut at 2s; still not accepted)"
  assert_ne "restarted_retired_sql_write_not_accepted_rc_nonzero" "0" "$w_rc"
  phases="$(awk -F'\t' 'NF && !seen[$1]++ {printf "%s%s", sep, $1; sep=","}' "$DEMO_DIR/phases.txt" 2>/dev/null || true)"
  obs "final_state" "voters=[$expected_voters] learners=[] revision=${REV_REPLACE:-?} old_leader=node$old_leader(retired) replaced_by=5 rows COUNT=$c SUM=$s"
  # 收尾：停止所有节点并断言无残留进程 / 端口
  stop_all_nodes
  sleep 0.2
  proc_count="$(demo_process_count)"
  listen_count="$(demo_listening_port_count)"
  assert_eq "no_residual_processes" "0" "${proc_count:-1}"
  assert_eq "no_residual_listening_ports" "0" "${listen_count:-1}"
  obs "residual" "processes=${proc_count:-?} listening_ports=${listen_count:-?}"
  return 0
}

# ── 收尾：证据表 + 摘要 + JSON + 退出码 ─────────────────────────────────────
print_step_table() {
  local sid name ok ms obs evidence res line
  _out "$(printf '%-4s %-18s %-6s %-9s %s' "STEP" "NAME" "RESULT" "TIME" "EVIDENCE")"
  while IFS=$'\t' read -r sid name ok ms obs evidence; do
    [[ -n "$sid" ]] || continue
    res="PASS"
    [[ "$ok" != "1" ]] && res="FAIL"
    line="$(printf '%-4s %-18s %-6s %-9s %s' "$sid" "$name" "$res" \
      "$(awk -v ms="$ms" 'BEGIN{printf "%.2fs", ms/1000}')" \
      "$(printf '%s' "$evidence" | cut -c1-110)")"
    _out "$line"
  done <"$DEMO_DIR/steps.tsv"
}

emit_report() { # <exit_code>
  local exit_code="$1" phases
  phases="$(awk -F'\t' 'NF && !seen[$1]++ {printf "%s%s", sep, $1; sep=","}' "$DEMO_DIR/phases.txt" 2>/dev/null || true)"
  DEMO_EXIT_CODE="$exit_code" \
    DEMO_DIR="$DEMO_DIR" \
    DEMO_OUT_DIR="$OUT_DIR" \
    DEMO_CI="$CI" \
    DEMO_KEEP="$KEEP" \
    DEMO_SCENE_KEPT="$SCENE_KEPT" \
    DEMO_RESULT="$RESULT_LABEL" \
    DEMO_STARTED_AT="$STARTED_AT" \
    DEMO_DURATION_MS="$DURATION_MS" \
    DEMO_FAILS="$FAILS" \
    DEMO_ASSERT_TOTAL="$ASSERT_TOTAL" \
    DEMO_ASSERT_PASS="$ASSERT_PASS" \
    DEMO_OS="$PLATFORM_OS" \
    DEMO_KERNEL="$PLATFORM_KERNEL" \
    DEMO_ARCH="$PLATFORM_ARCH" \
    DEMO_INITIAL_REV="$INITIAL_REV" \
    DEMO_REV_JOIN3="$REV_JOIN3" \
    DEMO_REV_JOIN4="$REV_JOIN4" \
    DEMO_REV_PROMOTE="$REV_PROMOTE" \
    DEMO_REV_REMOVE="$REV_REMOVE" \
    DEMO_REV_JOIN5="$REV_JOIN5" \
    DEMO_REV_REPLACE="$REV_REPLACE" \
    DEMO_FINAL_REV="$FINAL_REV" \
    DEMO_FINAL_VOTERS="$FINAL_VOTERS_CSV" \
    DEMO_FINAL_LEARNERS="$FINAL_LEARNERS_CSV" \
    DEMO_SNAP_INDEX="$SNAP_INDEX" \
    DEMO_OLD_LEADER="$OLD_LEADER_ID" \
    DEMO_REPLACED_BY="$REPLACED_BY" \
    DEMO_PHASES="$phases" \
    python3 - <<'PY'
import json
import os
import shutil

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


def opt_int(key):
    raw = env.get(key, "").strip()
    if raw == "":
        return None
    if raw.isdigit() or (raw.startswith("-") and raw[1:].isdigit()):
        return int(raw)
    return None


def opt_csv(key):
    raw = env.get(key, "").strip()
    if raw == "":
        return []
    return [int(x) for x in raw.split(",") if x.strip() != ""]


milestones = {
    "initial": opt_int("DEMO_INITIAL_REV"),
    "learner3_join": opt_int("DEMO_REV_JOIN3"),
    "learner4_join": opt_int("DEMO_REV_JOIN4"),
    "promote": opt_int("DEMO_REV_PROMOTE"),
    "remove": opt_int("DEMO_REV_REMOVE"),
    "learner5_join": opt_int("DEMO_REV_JOIN5"),
    "replace": opt_int("DEMO_REV_REPLACE"),
}
revisions = [v for v in milestones.values() if v is not None]
phases = [p for p in env.get("DEMO_PHASES", "").split(",") if p]
doc = {
    "schema": "bustub-demo/membership/1",
    "scenario": "membership",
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
    "final_voters": opt_csv("DEMO_FINAL_VOTERS"),
    "final_learners": opt_csv("DEMO_FINAL_LEARNERS"),
    "final_revision": opt_int("DEMO_FINAL_REV"),
    "revisions": revisions,
    "revision_milestones": milestones,
    "phases_observed": phases,
    "snapshot_index": opt_int("DEMO_SNAP_INDEX"),
    "old_leader_id": opt_int("DEMO_OLD_LEADER"),
    "replaced_by": opt_int("DEMO_REPLACED_BY"),
    "steps": steps,
    "artifacts": {
        "dir": demo_dir,
        "keep": env["DEMO_KEEP"] == "1",
        "scene_kept": env["DEMO_SCENE_KEPT"] == "1",
        "json": "demo.json",
    },
    "failures": failures,
}

json_path = os.path.join(demo_dir, "demo.json")
with open(json_path, "w", encoding="utf-8") as fh:
    json.dump(doc, fh, ensure_ascii=False, indent=2)
    fh.write("\n")

lines = []
lines.append("# BusTub 动态成员变更 SQL 演示 · 运行记录")
lines.append("")
lines.append(f"- 结果: **{doc['result']}**（exit_code={doc['exit_code']}）")
lines.append(f"- 场景: `{doc['scenario']}`（6 幕）")
lines.append(f"- 开始: {doc['started_at']}")
lines.append(f"- 总耗时: {doc['duration_ms'] / 1000.0:.2f} s")
lines.append(f"- 断言: {doc['assertions_passed']}/{doc['assertions_total']} 通过")
lines.append(
    f"- 最终 voters: `{doc['final_voters']}`；learners: `{doc['final_learners']}`；"
    f"final revision: `{doc['final_revision']}`"
)
lines.append(f"- revision 里程碑: `{json.dumps(doc['revision_milestones'], ensure_ascii=False)}`")
lines.append(
    f"- 快照 index: `{doc['snapshot_index']}`；旧 leader: `{doc['old_leader_id']}` → 新 voter: `{doc['replaced_by']}`"
)
lines.append(f"- 轮询观察到的 phase（不要求含 joint）: `{','.join(doc['phases_observed']) or '-'}`")
lines.append(
    f"- 平台: {doc['platform']['os']} {doc['platform']['kernel']} {doc['platform']['arch']}"
)
lines.append(
    f"- 现场: `{demo_dir}`（{'保留' if doc['artifacts']['scene_kept'] else '已清理'}）"
)
lines.append("")
lines.append("| STEP | NAME | RESULT | TIME | EVIDENCE |")
lines.append("|---|---|---|---|---|")
for step in steps:
    evidence = (step["evidence"] or "").replace("|", "\\|")[:200]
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

finish() {
  DURATION_MS=$(( $(_now_ms) - START_MS ))
  if [[ "$DEADLINE_S" -gt 0 && "$DURATION_MS" -gt $((DEADLINE_S * 1000)) ]]; then TIMEOUT_FLAG=1; fi
  local exit_code=0 result="PASS"
  if [[ "$TIMEOUT_FLAG" -eq 1 ]]; then
    exit_code=3
    result="TIMEOUT"
  elif [[ "$FAILS" -gt 0 ]]; then
    exit_code=1
    result="FAIL"
  fi
  RESULT_LABEL="$result"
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
  dur_s="$(awk -v ms="$DURATION_MS" 'BEGIN{printf "%.2f", ms/1000}')"
  if [[ "$exit_code" -eq 0 ]]; then
    _out " ${C_GREEN}RESULT: PASS${C_RESET}  duration=${dur_s}s  断言 ${ASSERT_PASS}/${ASSERT_TOTAL}  DEMO_DIR=$DEMO_DIR"
  elif [[ "$exit_code" -eq 3 ]]; then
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

  if [[ -n "$OUT_DIR" ]]; then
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
  init_workdir
  _out "============================================================================"
  _out " BusTub 动态成员变更 SQL 演示（6 幕：learner join → promote → 故障切换 → remove → replace/retired）"
  _out "============================================================================"
  _out "  scenario=$SCENARIO  keep=$KEEP  ci=$CI  deadline=${DEADLINE_S}s  timeout=${STEP_TIMEOUT}s  pace=${PACE}s"

  local pre rc
  preflight
  pre=$?
  if [[ "$pre" -ne 0 ]]; then
    _out "preflight: FAIL（退出码 2，未启动任何进程）"
    exit 2
  fi
  ports_init
  rc=$?
  if [[ "$rc" -ne 0 ]]; then
    _out "ports_init: FAIL（退出码 2，未启动任何进程）"
    exit 2
  fi
  _out "  raft 端口: ${RAFT_PORTS[*]}  metrics 端口: ${METRICS_PORTS[*]}"
  _out "  SQL client --ports: $SQL_PORTS（完整 6 个 raft 端口，按 node id 下标映射）  token=$TOKEN"

  step_gate && { run_step act1_start_cluster || FATAL=1; }
  step_gate && { run_step act2_sql_snapshot_tail || FATAL=1; }
  step_gate && { run_step act3_learners_join || FATAL=1; }
  step_gate && { run_step act4_promote || FATAL=1; }
  step_gate && { run_step act5_failover_and_shrink || FATAL=1; }
  step_gate && { run_step act6_replace_leader_retire || FATAL=1; }

  finish
  exit $?
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
  main "$@"
fi
