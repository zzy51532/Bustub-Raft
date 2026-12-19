#!/usr/bin/env bash
# =============================================================================
# scripts/demo/showcase_chaos.sh — 网络混沌专项展示（非 root，用户态 TCP 代理级）
#
# 真实启动 3 节点 KV Raft 进程（replicationd）+ 6 条有向链路各自的 net_proxy.py
# 用户态 TCP 代理 + 并发 workload（chaos-client），由 lincheck 检查历史线性一致性。
# 默认最小确定性场景集（单 seed=1，每场景默认 100 ops）：
#   1) healthy             无故障基线：启动、/readyz、稳定 leader、workload、lincheck、收敛
#   2) kill-leader         SIGKILL 当前 leader → 客户端重试到新 leader → 旧 leader 同目录重启追平
#   3) partition-follower  reset 切断一个 follower 的 4 条有向链路 → 少数派冻结、
#                          多数派继续提交、propose 被拒 → 愈合后收敛
#
# 覆盖边界：这是非 root 的 proxy 级网络混沌（net_proxy.py），不是 root 的
# netns/tc netem 全矩阵；不覆盖 loss/reorder/duplicate、SQL 后端、动态成员或全 7 场景 × 多 seed。
# 复用现有 scripts/chaos/run_chaos.py，不修改它；结论直接取自它写出的 report.json（不篡改）。
#
# 用法:
#   bash scripts/demo/showcase_chaos.sh --ci --out artifacts/demo_full/run1/chaos
#   bash scripts/demo/showcase_chaos.sh --ci
#   bash scripts/demo/showcase_chaos.sh --out /var/tmp/my-chaos-demo
#   bash scripts/demo/showcase_chaos.sh --help
#
# 退出码: 0=PASS，1=FAIL（含场景超时/失败），2=预检/参数错误。
# 依赖: bash, python3, coreutils(date/mktemp), flock(可选，用于并发互斥), build-linux 下
#       bin/{replicationd,raftctl,lincheck,chaos-client}，scripts/chaos/{run_chaos,net_proxy}.py。
# =============================================================================
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$ROOT" || { echo "showcase_chaos: 无法进入仓库根目录 $ROOT" >&2; exit 2; }

BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
OUT_DIR=""
CI=0
KEEP=0
DEADLINE_S=120
STEP_TIMEOUT_S=60
PACE_S=0.2
BASE_PORT=""
SEED=1
SCENARIOS="healthy,kill-leader,partition-follower"
ALLOWED_SCENARIOS="healthy,kill-follower,kill-leader,partition-follower,isolate-leader,split-brain-1-vs-2,delay-jitter"
START_MS=0
WORK_ROOT=""
WORK_KEPT=0
LOCK_MODE="none"
RESULTS_TSV=""
RENDER_STATE="ran"
RENDER_ERROR=""
SCENARIO_LIST=()

_now_ms() { date +%s%3N; }

log() {
  if [[ "$CI" -eq 1 ]]; then
    printf '%s\n' "$*" >&2
  else
    printf '%s\n' "$*"
  fi
}

usage() {
  cat <<'EOF'
用法: bash scripts/demo/showcase_chaos.sh [选项]

网络混沌专项演示（非 root，proxy 级）：3 节点 KV Raft（replicationd）+ 每链路 net_proxy.py
+ 并发 workload + lincheck。默认最小确定性场景集（seed=1）：
  healthy → kill-leader → partition-follower（每场景默认 100 ops；实测约 4–6 s/场景）。
覆盖边界：非 root 用户态 TCP 代理级网络混沌，不是 root 的 netns/tc netem 全矩阵。

选项:
  --ci                  人类日志走 stderr；stdout 只输出一行 JSON（schema=bustub-demo/chaos/1）；
                        并写 <out>/demo.json、<out>/summary.md
  --out <dir>           输出目录（相对路径相对仓库根；默认 /var/tmp/bustub-showcase-chaos-out/<时间戳>-<pid>）
  --deadline <秒>       总墙钟上限（默认 120；含等锁与各场景；场景超时/耗尽记 FAIL，退出码 1；
                        超时场景 SIGINT 清理的子进程宽限最多约 5 s，故收尾可能略晚于该值）
  --timeout <秒>        单个场景（run_chaos.py 进程）墙钟上限（默认 60；showcase_full 会传 15）。
                        到点先发 SIGINT 让 run_chaos.py 清理子进程并落盘报告（最多等 5 s 再 SIGKILL）
  --pace <秒>           场景间停顿（默认 0.2；--ci 强制 0）
  --keep                成功也保留临时 work 目录（失败/超时总是保留；路径见 JSON/summary）
  --seed <N>            传给 run_chaos.py 的 seed（默认 1，非负整数）
  --scenarios <csv>     覆盖默认场景集（KV/proxy 可选: healthy,kill-leader,kill-follower,
                        partition-follower,isolate-leader,split-brain-1-vs-2,delay-jitter）
  --base-port <P>       兼容参数，忽略（端口由 run_chaos.py 每次随机分配空闲端口）
  -h, --help            打印本帮助

退出码: 0=PASS，1=FAIL（含场景超时/失败），2=预检/参数错误。
环境变量: BUILD_DIR（默认 <仓库>/build-linux）。
产物（<out> 下）: demo.json、summary.md、runs/<场景>/{report.json,report.md,history.*,logs/,run.log}
示例:
  bash scripts/demo/showcase_chaos.sh --ci --out /var/tmp/chaos-demo/run1
  bash scripts/demo/showcase_chaos.sh --ci --scenarios healthy --seed 1
  bash scripts/demo/showcase_chaos.sh
EOF
}

_need_arg() { # <option> <value>...
  if [[ $# -lt 2 || -z "${2:-}" ]]; then
    echo "showcase_chaos: $1 需要一个参数" >&2
    usage >&2
    exit 2
  fi
}

_arg_error() {
  echo "showcase_chaos: $*" >&2
  exit 2
}

parse_args() {
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --ci) CI=1; PACE_S=0; shift ;;
      --keep) KEEP=1; shift ;;
      --out) _need_arg "$@"; OUT_DIR="$2"; shift 2 ;;
      --out=*) OUT_DIR="${1#*=}"; [[ -n "$OUT_DIR" ]] || _arg_error "--out 不能为空"; shift ;;
      --deadline) _need_arg "$@"; DEADLINE_S="$2"; shift 2 ;;
      --deadline=*) DEADLINE_S="${1#*=}"; shift ;;
      --timeout) _need_arg "$@"; STEP_TIMEOUT_S="$2"; shift 2 ;;
      --timeout=*) STEP_TIMEOUT_S="${1#*=}"; shift ;;
      --pace) _need_arg "$@"; PACE_S="$2"; shift 2 ;;
      --pace=*) PACE_S="${1#*=}"; shift ;;
      --base-port) _need_arg "$@"; BASE_PORT="$2"; shift 2 ;;
      --base-port=*) BASE_PORT="${1#*=}"; shift ;;
      --seed) _need_arg "$@"; SEED="$2"; shift 2 ;;
      --seed=*) SEED="${1#*=}"; shift ;;
      --scenarios) _need_arg "$@"; SCENARIOS="$2"; shift 2 ;;
      --scenarios=*) SCENARIOS="${1#*=}"; shift ;;
      -h | --help) usage; exit 0 ;;
      *) echo "showcase_chaos: 未知参数: $1" >&2; usage >&2; exit 2 ;;
    esac
  done

  if [[ -z "$OUT_DIR" ]]; then
    OUT_DIR="/var/tmp/bustub-showcase-chaos-out/$(date +%Y%m%d-%H%M%S)-$$"
  elif [[ "$OUT_DIR" != /* ]]; then
    OUT_DIR="$ROOT/$OUT_DIR"
  fi
  if [[ "$BUILD_DIR" != /* ]]; then
    BUILD_DIR="$ROOT/$BUILD_DIR"
  fi

  if ! [[ "$DEADLINE_S" =~ ^[1-9][0-9]{0,5}$ ]] || (( DEADLINE_S > 86400 )); then
    _arg_error "--deadline 必须是 1..86400 的整数秒（收到 '$DEADLINE_S'）"
  fi
  if ! [[ "$STEP_TIMEOUT_S" =~ ^[1-9][0-9]{0,5}$ ]] || (( STEP_TIMEOUT_S > 86400 )); then
    _arg_error "--timeout 必须是 1..86400 的整数秒（收到 '$STEP_TIMEOUT_S'）"
  fi
  if ! [[ "$PACE_S" =~ ^[0-9]+([.][0-9]+)?$ ]] || (( ${#PACE_S} > 8 )); then
    _arg_error "--pace 必须是非负秒数，如 0、0.2、1.5（收到 '$PACE_S'）"
  fi
  if [[ -n "$BASE_PORT" ]] && ! [[ "$BASE_PORT" =~ ^[0-9]{1,5}$ ]]; then
    _arg_error "--base-port 必须是整数（收到 '$BASE_PORT'）"
  fi
  if ! [[ "$SEED" =~ ^[0-9]{1,19}$ ]]; then
    _arg_error "--seed 必须是非负整数（最多 19 位，收到 '$SEED'）"
  fi
  if [[ -z "$SCENARIOS" || "$SCENARIOS" == ,* || "$SCENARIOS" == *, || "$SCENARIOS" == *,,* ]]; then
    _arg_error "--scenarios 必须是非空、逗号分隔的场景名列表（收到 '$SCENARIOS'）"
  fi

  SCENARIO_LIST=()
  local seen=" " s
  IFS=',' read -r -a SCENARIO_LIST <<< "$SCENARIOS"
  if (( ${#SCENARIO_LIST[@]} == 0 )); then
    _arg_error "--scenarios 不能为空"
  fi
  for s in "${SCENARIO_LIST[@]}"; do
    if [[ ",$ALLOWED_SCENARIOS," != *",$s,"* ]]; then
      _arg_error "--scenarios 含未知/不支持场景 '$s'（KV/proxy 支持: $ALLOWED_SCENARIOS）"
    fi
    if [[ "$seen" == *" $s "* ]]; then
      _arg_error "--scenarios 含重复场景 '$s'"
    fi
    seen+="$s "
  done
}

render_result() {
  env \
    CHAOS_STATE="$RENDER_STATE" \
    CHAOS_PRECHECK_ERROR="${RENDER_ERROR:-}" \
    CHAOS_OUT_DIR="$OUT_DIR" \
    CHAOS_CI="$CI" \
    CHAOS_START_MS="${START_MS:-0}" \
    CHAOS_SEED="$SEED" \
    CHAOS_SCENARIOS="$SCENARIOS" \
    CHAOS_RESULTS_TSV="${RESULTS_TSV:-}" \
    CHAOS_WORK_ROOT="${WORK_ROOT:-}" \
    CHAOS_WORK_KEPT="${WORK_KEPT:-0}" \
    CHAOS_KEEP="$KEEP" \
    CHAOS_BUILD_DIR="$BUILD_DIR" \
    CHAOS_LOCK_MODE="${LOCK_MODE:-none}" \
    CHAOS_TIMEOUT_S="$STEP_TIMEOUT_S" \
    CHAOS_DEADLINE_S="$DEADLINE_S" \
    PYTHONDONTWRITEBYTECODE=1 \
    python3 - <<'PY'
import datetime
import json
import os
import sys
import time
from pathlib import Path

SCHEMA = "bustub-demo/chaos/1"
OUT_DIR = Path(os.environ.get("CHAOS_OUT_DIR") or ".")
CI = os.environ.get("CHAOS_CI") == "1"
STATE = os.environ.get("CHAOS_STATE", "ran")
SEED_TEXT = os.environ.get("CHAOS_SEED", "1")
try:
    SEED = int(SEED_TEXT)
except ValueError:
    SEED = SEED_TEXT
SCENARIO_NAMES = [s for s in (os.environ.get("CHAOS_SCENARIOS") or "").split(",") if s]
START_MS = int(os.environ.get("CHAOS_START_MS") or 0)
NOW_MS = int(time.time() * 1000)
DURATION_MS = max(0, NOW_MS - START_MS) if START_MS > 0 else 0
WORK_ROOT = os.environ.get("CHAOS_WORK_ROOT", "")
WORK_KEPT = os.environ.get("CHAOS_WORK_KEPT") == "1"
KEEP = os.environ.get("CHAOS_KEEP") == "1"
BUILD_DIR = os.environ.get("CHAOS_BUILD_DIR", "")
LOCK_MODE = os.environ.get("CHAOS_LOCK_MODE", "none")

DEFAULT_SET = ["healthy", "kill-leader", "partition-follower"]
IS_DEFAULT_SET = SCENARIO_NAMES == DEFAULT_SET
SCENARIO_TEXT = ", ".join(SCENARIO_NAMES) if SCENARIO_NAMES else "(none)"

SCOPE = (
    "非 root、用户态逐链路 TCP 代理（scripts/chaos/net_proxy.py）级网络混沌；"
    f"本次场景: {SCENARIO_TEXT}；seed={SEED_TEXT}；3 节点 KV（replicationd）+ 并发 workload + lincheck。"
    + ("默认最小确定性场景集（healthy + kill-leader + partition-follower，单 seed）。"
       if IS_DEFAULT_SET else "本次通过 --scenarios/--seed 覆盖了默认场景集。")
    + "不是 root 的 netns/tc netem 全矩阵。"
)
LIMITATIONS = [
    "非 root 的用户态 TCP 代理级网络混沌（net_proxy.py：pass/reset/delay/jitter 等），不是 root 的 "
    "netns/tc netem 全矩阵；本次未覆盖 loss/reorder/duplicate、SQL 后端、membership-reconfig。",
    ("默认仅 healthy + kill-leader + partition-follower（seed=1），每个场景 workload 默认 100 ops"
     "（50 写 + 50 读）；" if IS_DEFAULT_SET else
     f"本次通过参数覆盖场景集/seed：{SCENARIO_TEXT}，seed={SEED_TEXT}；")
    + "完整 7 场景 × 多 seed 矩阵请用 scripts/linux/verify_chaos.sh 或 scripts/chaos/run_chaos.py 另行执行。",
    "线性一致性由仓库现有 lincheck 检查；超过 256 个成功操作的 history 由 run_chaos.py 拆成 "
    "value-closed 子集验证（默认 100 ops 直接整文件检查）。",
    "端口由 run_chaos.py 每次随机分配空闲端口；不依赖 root、netns、tc/netem；脚本用 /var/tmp 下的 "
    "flock 锁避免本演示并发运行。",
]


def fmt_dur(ms):
    try:
        return f"{float(ms) / 1000.0:.2f} s"
    except (TypeError, ValueError):
        return "n/a"


def md_cell(text, limit=260):
    value = str(text if text is not None else "")
    value = value.replace("\r", " ").replace("\n", " ").replace("|", "\\|")
    if len(value) > limit:
        value = value[: limit - 1] + "…"
    return value


def fault_summary(fault):
    if not isinstance(fault, dict):
        return {}
    keys = [
        "kind", "old_leader", "new_leader", "minority_node", "minority_was_leader",
        "majority_nodes", "majority_leader", "links_cut", "rto_ms", "delay_ms",
        "jitter_ms", "total_delayed_chunks", "killed_follower", "leader",
        "restart_to_ready_ms", "kill_to_converged_ms",
    ]
    out = {}
    for key in keys:
        value = fault.get(key)
        if isinstance(value, (str, int, float, bool, list)):
            out[key] = value
    return out


def scenario_detail(scenario, report, scenario_ok, gate_reasons, ops, lin, fault):
    if report is None:
        return "未通过: " + ("；".join(gate_reasons) if gate_reasons else "无报告")
    parts = []
    if ops:
        parts.append(
            f"ops {ops.get('ok')}/{ops.get('total')} ok（failed={ops.get('failed', 0)}, "
            f"unknown={ops.get('unknown', 0)}, retries={ops.get('retries', 0)}）"
        )
    if lin:
        parts.append(f"lincheck={lin.get('verdict')}")
    scenario_specific = []
    if scenario == "kill-leader" and fault:
        scenario_specific.append(
            f"old_leader={fault.get('old_leader')} → new_leader={fault.get('new_leader')}, "
            f"RTO={fault.get('rto_ms')} ms；旧 leader 重启追平后收敛"
        )
    elif scenario == "partition-follower" and fault:
        role = "leader" if fault.get("minority_was_leader") else "follower"
        scenario_specific.append(
            f"minority={fault.get('minority_node')}（{role}），links_cut={fault.get('links_cut')}，"
            f"RTO={fault.get('rto_ms')} ms；少数派冻结、多数派继续、愈合收敛"
        )
    elif scenario == "healthy":
        scenario_specific.append("3 节点收敛")
    if scenario_ok:
        parts.extend(scenario_specific)
    if not scenario_ok:
        parts.append("未通过: " + "；".join(gate_reasons or ["见失败断言"]))
    return "；".join(parts)


def build_markdown(doc):
    lines = []
    add = lines.append
    add("# 网络混沌专项演示汇总（bustub-demo/chaos/1）")
    add("")
    add(f"- 总结果: **{doc['result']}**（退出码 {doc['exit_code']}）")
    add(f"- 本次场景（按顺序）: {', '.join('`' + s + '`' for s in doc['scenarios_run'])}")
    add(f"- seed: {doc['seed']}")
    add(f"- 断言: {doc['assertions_passed']}/{doc['assertions_total']}")
    if doc["result"] != "PRECHECK_ERROR":
        report_passed = sum(r.get("checks_passed", 0) for r in doc["scenarios"])
        report_total = sum(r.get("checks_total", 0) for r in doc["scenarios"])
        runner_total = len(doc["scenarios"])
        runner_passed = sum(
            1 for step in doc["steps"]
            if step.get("kind") == "check" and step["name"].endswith(".runner") and step["ok"]
        )
        add(
            f"- 断言构成: report.json 检查 {report_passed}/{report_total} + "
            f"每场景 runner 门禁 {runner_passed}/{runner_total}"
        )
    add(f"- 总耗时: {fmt_dur(doc['duration_ms'])}（{doc['duration_ms']} ms）")
    add(f"- 范围: {doc['scope']}")
    add(f"- 后端/网络层: {doc['backend']} / {doc['network']}（proxy，非 root）")
    add(f"- 输出目录: `{doc['out_dir']}`")
    if doc.get("work_root"):
        state_text = "已保留" if doc["work_kept"] else "已清理"
        add(f"- 临时 work 根目录: `{doc['work_root']}`（{state_text}）")
    add("")
    if doc["result"] == "PRECHECK_ERROR":
        add("## 预检失败")
        add("")
        for failure in doc["failures"]:
            add(f"- {md_cell(failure['step'], 60)}: {md_cell(failure['reason'], 800)}")
    else:
        add("## 场景结果")
        add("")
        add("| 场景 | 结果 | 耗时 | 断言(报告检查) | ops（ok/total；failed/unknown；retries） | lincheck | 关键观察 |")
        add("|---|---|---:|---|---|---|---|")
        for rollup in doc["scenarios"]:
            ops = rollup.get("operations") or {}
            lin = rollup.get("lincheck") or {}
            if ops:
                ops_text = (
                    f"{ops.get('ok')}/{ops.get('total')}；failed={ops.get('failed')}，"
                    f"unknown={ops.get('unknown')}，retries={ops.get('retries')}"
                )
            else:
                ops_text = "n/a"
            lin_text = str(lin.get("verdict")) if lin else "n/a"
            add(
                f"| {rollup['name']} | {rollup['result']} | {fmt_dur(rollup['duration_ms'])} | "
                f"{rollup['checks_passed']}/{rollup['checks_total']} | {ops_text} | {lin_text} | "
                f"{md_cell(rollup.get('detail', ''))} |"
            )
        add("")
        add("## 断言明细（含每场景 runner 门禁）")
        add("")
        add("| 检查 | 结果 | 观察 |")
        add("|---|---|---|")
        for step in doc["steps"]:
            if step.get("kind") != "check":
                continue
            obs = step.get("observations") or {}
            add(
                f"| `{step['name']}` | {'PASS' if step['ok'] else 'FAIL'} | "
                f"{md_cell(obs.get('detail', ''))} |"
            )
        add("")
        add("## 失败")
        add("")
        if doc["failures"]:
            for failure in doc["failures"]:
                add(f"- `{failure['step']}`: {md_cell(failure['reason'], 700)}")
        else:
            add("- 无")
    add("")
    add("## 范围与边界")
    add("")
    for item in doc["limitations"]:
        add(f"- {item}")
    add("")
    add("## 复现")
    add("")
    add("```bash")
    if IS_DEFAULT_SET and str(doc["seed"]) == "1":
        add("bash scripts/demo/showcase_chaos.sh --ci --out <out-dir>")
    else:
        add(
            f"bash scripts/demo/showcase_chaos.sh --ci --scenarios {','.join(doc['scenarios_run'])} "
            f"--seed {doc['seed']} --out <out-dir>"
        )
    add("```")
    return "\n".join(lines) + "\n"


def write_outputs(doc, markdown):
    try:
        OUT_DIR.mkdir(parents=True, exist_ok=True)
        with open(OUT_DIR / "demo.json", "w", encoding="utf-8", newline="\n") as handle:
            handle.write(json.dumps(doc, ensure_ascii=False, indent=2) + "\n")
        with open(OUT_DIR / "summary.md", "w", encoding="utf-8", newline="\n") as handle:
            handle.write(markdown)
        return True
    except OSError as exc:
        print(f"showcase_chaos: 写输出文件失败（{OUT_DIR}）: {exc}", file=sys.stderr)
        return False


def emit(doc):
    if CI:
        print(json.dumps(doc, ensure_ascii=False, separators=(",", ":")))
        return
    print(f"网络混沌专项演示: {doc['result']}（退出码 {doc['exit_code']}）")
    print(f"  场景: {', '.join(doc['scenarios_run'])}")
    print(
        f"  seed: {doc['seed']}  断言: {doc['assertions_passed']}/{doc['assertions_total']}  "
        f"总耗时: {fmt_dur(doc['duration_ms'])}（{doc['duration_ms']} ms）"
    )
    print(f"  范围: {doc['scope']}")
    if doc.get("work_root"):
        print(f"  work: {doc['work_root']}（{'已保留' if doc['work_kept'] else '已清理'}）")
    print(f"  输出目录: {doc['out_dir']}")
    if doc["result"] == "PRECHECK_ERROR":
        for failure in doc["failures"]:
            print(f"  [预检失败] {failure['reason']}")
    else:
        for rollup in doc["scenarios"]:
            status = "PASS" if rollup["ok"] else "FAIL"
            print(
                f"  [{status}] {rollup['name']}  {fmt_dur(rollup['duration_ms'])}  "
                f"{rollup.get('detail', '')}"
            )
            print(f"         报告: {rollup.get('report') or 'n/a'}")
        for failure in doc["failures"]:
            print(f"  [FAIL] {failure['step']}: {failure['reason']}")
    print(f"  产物: {doc['out_dir']}/demo.json, {doc['out_dir']}/summary.md")
    print("  覆盖边界: 非 root 用户态 TCP 代理级（proxy）网络混沌，不是 netns/netem 全矩阵。")


steps = []
rollups = []
failures = []
assertions_passed = 0
assertions_total = 0
exit_code = 1
result = "FAIL"

if STATE == "precheck_error":
    msg = os.environ.get("CHAOS_PRECHECK_ERROR") or "precheck failed"
    result = "PRECHECK_ERROR"
    exit_code = 2
    steps.append({
        "name": "precheck", "kind": "precheck", "ok": False, "scenario": None,
        "observations": {"detail": msg},
    })
    failures.append({"step": "precheck", "reason": msg})
else:
    rows = {}
    for line in (os.environ.get("CHAOS_RESULTS_TSV") or "").splitlines():
        if not line.strip():
            continue
        parts = line.split("\t")
        if len(parts) < 6:
            continue
        scenario, ran, rc, dur, limit_ms, note = parts[:6]
        try:
            rows[scenario] = {
                "ran": ran == "1", "rc": int(rc), "duration_ms": int(dur),
                "limit_ms": int(limit_ms), "note": note,
            }
        except ValueError:
            rows[scenario] = {
                "ran": False, "rc": -1, "duration_ms": 0, "limit_ms": 0,
                "note": "malformed result row",
            }

    for scenario in SCENARIO_NAMES:
        row = rows.get(
            scenario,
            {"ran": False, "rc": -1, "duration_ms": 0, "limit_ms": 0, "note": "missing result row"},
        )
        run_dir = OUT_DIR / "runs" / scenario
        report_path = run_dir / "report.json"
        run_log = run_dir / "run.log"
        report = None
        report_error = None
        if row["ran"]:
            if report_path.is_file():
                try:
                    with open(report_path, "r", encoding="utf-8") as handle:
                        loaded = json.load(handle)
                    if isinstance(loaded, dict):
                        report = loaded
                    else:
                        report_error = "report.json is not a JSON object"
                except Exception as exc:  # noqa: BLE001
                    report_error = f"report.json unreadable: {type(exc).__name__}: {exc}"
            else:
                report_error = "report.json missing"

        report_checks = []
        if report is not None:
            checks = report.get("checks")
            if isinstance(checks, dict):
                for cname, cdata in checks.items():
                    if isinstance(cdata, dict) and isinstance(cdata.get("ok"), bool):
                        report_checks.append((cname, cdata["ok"], str(cdata.get("detail", ""))))
                    else:
                        report_checks.append((cname, False, "malformed check entry (missing boolean ok)"))

        gate_reasons = []
        if not row["ran"]:
            gate_reasons.append(row["note"] or "scenario was not run")
        else:
            if row["rc"] != 0:
                if row["rc"] in (124, 137):
                    gate_reasons.append(
                        f"run_chaos.py 超时（rc={row['rc']}，场景上限 {row['limit_ms']} ms）"
                    )
                else:
                    gate_reasons.append(f"run_chaos.py 退出码 {row['rc']}")
            if report is None:
                gate_reasons.append(report_error or "report.json missing")
            else:
                if report.get("result") != "PASS":
                    fail = report.get("failure") or {}
                    extra = ""
                    if isinstance(fail, dict) and fail:
                        extra = f" ({fail.get('stage')}: {fail.get('reason')})"
                    gate_reasons.append(f"report.result={report.get('result')!r}{extra}")
                if report.get("scenario") != scenario:
                    gate_reasons.append(f"report.scenario={report.get('scenario')!r} != {scenario!r}")
                if report.get("seed") != SEED:
                    gate_reasons.append(f"report.seed={report.get('seed')!r} != {SEED!r}")
                if report.get("backend") != "kv" or report.get("network") != "proxy":
                    gate_reasons.append(
                        f"report backend/network={report.get('backend')!r}/{report.get('network')!r} "
                        "!= 'kv'/'proxy'"
                    )
                lin_doc = report.get("lincheck") if isinstance(report.get("lincheck"), dict) else {}
                if lin_doc.get("verdict") != "PASS":
                    gate_reasons.append(f"lincheck.verdict={lin_doc.get('verdict')!r}")
                checks_doc = report.get("checks") if isinstance(report.get("checks"), dict) else {}
                for required in ("lincheck", "convergence"):
                    entry = checks_doc.get(required)
                    if not (isinstance(entry, dict) and entry.get("ok") is True):
                        gate_reasons.append(f"checks.{required}.ok is not true")
                if report.get("cleanup_warnings"):
                    gate_reasons.append(
                        "cleanup_warnings: " + "; ".join(str(x) for x in report["cleanup_warnings"])
                    )
        for cname, cok, _detail in report_checks:
            if not cok:
                gate_reasons.append(f"checks.{cname}.ok=false")
        gate_ok = not gate_reasons

        report_check_steps = []
        for cname, cok, detail in report_checks:
            report_check_steps.append({
                "name": f"{scenario}.{cname}", "kind": "check", "ok": bool(cok),
                "scenario": scenario, "observations": {"detail": detail},
            })
        gate_step = {
            "name": f"{scenario}.runner", "kind": "check", "ok": gate_ok, "scenario": scenario,
            "observations": {
                "rc": row["rc"],
                "ran": row["ran"],
                "limit_ms": row["limit_ms"],
                "measured_ms": row["duration_ms"],
                "report_result": report.get("result") if report is not None else None,
                "lincheck_verdict": (
                    (report.get("lincheck") or {}).get("verdict")
                    if report is not None and isinstance(report.get("lincheck"), dict) else None
                ),
                "detail": (
                    "rc=0；report.json result=PASS；lincheck verdict=PASS；backend/network=kv/proxy；seed 匹配"
                    if gate_ok else "；".join(gate_reasons)
                ),
            },
        }
        all_checks_ok = gate_ok and all(step["ok"] for step in report_check_steps)
        scenario_ok = all_checks_ok

        ops = report.get("operations") if report and isinstance(report.get("operations"), dict) else {}
        lin = report.get("lincheck") if report and isinstance(report.get("lincheck"), dict) else {}
        fault = report.get("fault") if report and isinstance(report.get("fault"), dict) else {}
        rollup = {
            "name": scenario,
            "ok": scenario_ok,
            "result": "PASS" if scenario_ok else "FAIL",
            "seed": SEED,
            "duration_ms": row["duration_ms"],
            "rc": row["rc"],
            "ran": row["ran"],
            "report_duration_ms": report.get("duration_ms") if report is not None else None,
            "operations": {
                k: ops.get(k)
                for k in ("total", "ok", "failed", "unknown", "retries", "ops_with_retries",
                          "writes_ok", "reads_ok")
                if k in ops
            } if ops else {},
            "lincheck": {
                k: lin.get(k)
                for k in ("verdict", "covered_ops", "coverage_complete", "successful_ops", "history_ops")
                if k in lin
            } if lin else {},
            "fault": fault_summary(fault),
            "report": str(report_path) if report_path.is_file() else None,
            "log": str(run_log) if run_log.is_file() else None,
            "checks_passed": sum(1 for step in report_check_steps if step["ok"]),
            "checks_total": len(report_check_steps),
        }
        rollup["detail"] = scenario_detail(scenario, report, scenario_ok, gate_reasons, ops, lin, fault)

        rollup_obs = {
            "result": rollup["result"],
            "seed": SEED,
            "duration_ms": rollup["duration_ms"],
            "report_duration_ms": rollup["report_duration_ms"],
            "rc": row["rc"],
            "checks_passed": rollup["checks_passed"],
            "checks_total": rollup["checks_total"],
            "operations": rollup["operations"],
            "lincheck": rollup["lincheck"],
            "fault": rollup["fault"],
            "detail": rollup["detail"],
            "report": rollup["report"],
            "log": rollup["log"],
        }
        steps.append({
            "name": scenario, "kind": "scenario", "ok": scenario_ok, "scenario": scenario,
            "observations": rollup_obs,
        })
        for step in report_check_steps + [gate_step]:
            assertions_total += 1
            if step["ok"]:
                assertions_passed += 1
            steps.append(step)
            if not step["ok"]:
                failures.append({
                    "step": step["name"],
                    "reason": step["observations"].get("detail") or "check failed",
                })
        rollups.append(rollup)

    all_ok = (
        bool(rollups)
        and len(rollups) == len(SCENARIO_NAMES)
        and all(rollup["ok"] for rollup in rollups)
        and not failures
        and assertions_total > 0
        and assertions_passed == assertions_total
    )
    result = "PASS" if all_ok else "FAIL"
    exit_code = 0 if all_ok else 1

doc = {
    "schema": SCHEMA,
    "result": result,
    "assertions_passed": assertions_passed,
    "assertions_total": assertions_total,
    "duration_ms": DURATION_MS,
    "seed": SEED,
    "network": "proxy",
    "backend": "kv",
    "scenarios_run": SCENARIO_NAMES,
    "scope": SCOPE,
    "scenarios": rollups,
    "steps": steps,
    "failures": failures,
    "out_dir": str(OUT_DIR),
    "runs_dir": str(OUT_DIR / "runs"),
    "work_root": WORK_ROOT,
    "work_kept": WORK_KEPT,
    "keep": KEEP,
    "build_dir": BUILD_DIR,
    "lock": LOCK_MODE,
    "limits": {"deadline_s": os.environ.get("CHAOS_DEADLINE_S", ""),
               "step_timeout_s": os.environ.get("CHAOS_TIMEOUT_S", "")},
    "limitations": LIMITATIONS,
    "exit_code": exit_code,
    "generated_at": datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds"),
}

markdown = build_markdown(doc)
if not write_outputs(doc, markdown):
    doc["result"] = "ERROR"
    doc["exit_code"] = 2
    exit_code = 2
emit(doc)
sys.exit(exit_code)
PY
}

precheck_fail() {
  local msg="$1"
  echo "showcase_chaos: 预检失败: $msg" >&2
  RENDER_STATE="precheck_error"
  RENDER_ERROR="$msg"
  render_result
  exit 2
}

preflight() {
  local missing=() b
  if ! command -v python3 >/dev/null 2>&1; then
    echo "showcase_chaos: 预检失败: 找不到 python3（需要 Python 3 运行 run_chaos.py 与汇总）" >&2
    exit 2
  fi
  command -v mktemp >/dev/null 2>&1 || missing+=("命令 mktemp（coreutils）")
  command -v date >/dev/null 2>&1 || missing+=("命令 date（coreutils）")
  [[ -r "$ROOT/scripts/chaos/run_chaos.py" ]] || missing+=("脚本 $ROOT/scripts/chaos/run_chaos.py")
  [[ -r "$ROOT/scripts/chaos/net_proxy.py" ]] || missing+=("脚本 $ROOT/scripts/chaos/net_proxy.py")
  for b in replicationd raftctl lincheck chaos-client; do
    [[ -x "$BUILD_DIR/bin/$b" ]] || missing+=("可执行文件 $BUILD_DIR/bin/$b")
  done
  if (( ${#missing[@]} > 0 )); then
    local joined="" item
    for item in "${missing[@]}"; do
      joined+="${item}；"
    done
    joined="${joined%；}"
    precheck_fail "缺少依赖: ${joined}（先构建 build-linux，或设置 BUILD_DIR 指向含 bin/ 的构建目录）"
  fi
}

main() {
  parse_args "$@"
  START_MS="$(_now_ms)"
  preflight

  if ! mkdir -p "$OUT_DIR" 2>/dev/null; then
    precheck_fail "无法创建输出目录: $OUT_DIR"
  fi
  if ! OUT_DIR="$(cd "$OUT_DIR" 2>/dev/null && pwd)"; then
    precheck_fail "无法进入输出目录"
  fi
  if ! mkdir -p "$OUT_DIR/runs" 2>/dev/null; then
    precheck_fail "无法创建输出子目录: $OUT_DIR/runs"
  fi

  # 同一时间只允许一个本演示实例：在 /var/tmp 下用 flock 串行化（等锁时间计入 --deadline）。
  if command -v flock >/dev/null 2>&1; then
    local lock_file="/var/tmp/bustub-showcase-chaos.lock"
    local elapsed_ms remaining_s
    if { exec 9>"$lock_file"; } 2>/dev/null; then
      elapsed_ms=$(( $(_now_ms) - START_MS ))
      remaining_s=$(( DEADLINE_S - elapsed_ms / 1000 ))
      (( remaining_s < 1 )) && remaining_s=1
      if flock -w "$remaining_s" 9; then
        LOCK_MODE="flock:$lock_file"
      else
        precheck_fail "另一个网络混沌演示正在运行（等待锁 $lock_file 超过 ${remaining_s}s）；请串行运行"
      fi
    else
      log "note: 无法打开锁文件 $lock_file，跳过并发互斥"
    fi
  else
    log "note: 未找到 flock，跳过并发互斥"
  fi

  # 临时 work 目录（run_chaos.py 的 --work-root）放 /var/tmp；不可写时退回 out 目录下。
  local work_parent=""
  if ! WORK_ROOT="$(mktemp -d /var/tmp/bustub-showcase-chaos.XXXXXX 2>/dev/null)"; then
    WORK_ROOT=""
    work_parent="$OUT_DIR/chaos-work"
    mkdir -p "$work_parent" 2>/dev/null || true
    WORK_ROOT="$(mktemp -d "$work_parent/work.XXXXXX" 2>/dev/null)" || \
      precheck_fail "无法创建临时 work 目录（尝试过 /var/tmp 与 $work_parent）"
  fi
  WORK_PARENT="$work_parent"

  log "网络混沌专项演示（非 root，proxy 级；schema=bustub-demo/chaos/1）"
  log "  scenarios=$SCENARIOS seed=$SEED deadline=${DEADLINE_S}s step_timeout=${STEP_TIMEOUT_S}s pace=$PACE_S keep=$KEEP"
  log "  out=$OUT_DIR"
  log "  work_root=$WORK_ROOT"
  if [[ -n "$BASE_PORT" ]]; then
    log "  note: --base-port $BASE_PORT 被忽略（run_chaos.py 每次随机分配空闲端口）"
  fi
  if [[ "$CI" -eq 0 ]]; then
    echo "覆盖边界: 非 root 用户态 TCP 代理级网络混沌（proxy），不是 netns/netem 全矩阵。"
  fi

  local idx=0 total=${#SCENARIO_LIST[@]} scenario remaining_ms limit_ms limit_s
  local run_dir run_log result_file t0 t1 rc dur note timed_out
  local -a chaos_cmd
  for scenario in "${SCENARIO_LIST[@]}"; do
    idx=$((idx + 1))
    remaining_ms=$(( DEADLINE_S * 1000 - ( $(_now_ms) - START_MS ) ))
    limit_ms=$(( STEP_TIMEOUT_S * 1000 ))
    if (( remaining_ms < limit_ms )); then
      limit_ms=$remaining_ms
    fi
    run_dir="$OUT_DIR/runs/$scenario"
    run_log="$run_dir/run.log"
    result_file="$run_dir/.run_result.tsv"
    if (( limit_ms < 500 )); then
      log "[$idx/$total] $scenario: 跳过（--deadline 剩余 ${remaining_ms} ms 不足）"
      RESULTS_TSV+="${scenario}"$'\t'"0"$'\t'"-1"$'\t'"0"$'\t'"0"$'\t'"deadline budget exhausted before scenario"$'\n'
      continue
    fi
    rm -rf -- "$run_dir"
    mkdir -p -- "$run_dir" || precheck_fail "无法创建场景输出目录: $run_dir"
    limit_s="$(printf '%d.%03d' $((limit_ms / 1000)) $((limit_ms % 1000)))"
    log "[$idx/$total] $scenario（seed=$SEED, network=proxy, backend=kv, 上限 ${limit_s}s）..."
    chaos_cmd=(python3 "$ROOT/scripts/chaos/run_chaos.py" --scenario "$scenario" --seed "$SEED" \
      --backend kv --network proxy --build-dir "$BUILD_DIR" --work-root "$WORK_ROOT" --out "$run_dir")
    if [[ "$KEEP" -eq 1 ]]; then
      chaos_cmd+=(--keep-work)
    fi
    # 用内置 Python 启动器限时运行 run_chaos.py：到点先发 SIGINT（KeyboardInterrupt 走 run_chaos.py
    # 的 finally 清理子进程组并写报告），最多等 5 s；仍不退出才 SIGKILL。这样超时不会泄漏
    # replicationd / net_proxy 进程（WSL 自带的 uutils timeout -k 会立刻 SIGKILL，不能直接用）。
    rm -f "$result_file"
    PYTHONDONTWRITEBYTECODE=1 python3 - "$limit_ms" "$result_file" "${chaos_cmd[@]}" >"$run_log" 2>&1 <<'PY'
import signal
import subprocess
import sys
import time

limit_ms = int(sys.argv[1])
result_path = sys.argv[2]
cmd = sys.argv[3:]
t0 = time.monotonic()
timed_out = False
rc = 125
try:
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=sys.stdout, stderr=subprocess.STDOUT)
except OSError as exc:
    print(f"showcase_chaos: 无法启动 run_chaos.py: {exc}", flush=True)
    rc = 127
else:
    try:
        rc = proc.wait(timeout=max(0.001, limit_ms / 1000.0))
    except subprocess.TimeoutExpired:
        timed_out = True
        try:
            proc.send_signal(signal.SIGINT)
        except ProcessLookupError:
            pass
        try:
            rc = proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            try:
                proc.kill()
            except ProcessLookupError:
                pass
            try:
                rc = proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                rc = -9
duration_ms = int((time.monotonic() - t0) * 1000)
if timed_out:
    rc_code = 124
elif rc < 0:
    rc_code = 128 + (-rc)
else:
    rc_code = rc
with open(result_path, "w", encoding="utf-8", newline="\n") as handle:
    handle.write(f"{rc_code}\t{1 if timed_out else 0}\t{duration_ms}\n")
PY
    rc=125
    timed_out=0
    dur=0
    if [[ -f "$result_file" ]]; then
      IFS=$'\t' read -r rc timed_out dur < "$result_file" || true
    fi
    [[ "$rc" =~ ^[0-9]{1,3}$ ]] || rc=125
    [[ "$timed_out" =~ ^[01]$ ]] || timed_out=0
    [[ "$dur" =~ ^[0-9]+$ ]] || dur=0
    rm -f "$result_file"
    if (( timed_out == 1 )); then
      note="timeout after ${limit_s}s"
    elif (( rc == 0 )); then
      note="ok"
    elif (( rc == 124 || rc == 137 )); then
      note="timeout after ${limit_s}s"
    else
      note="exit code $rc"
    fi
    RESULTS_TSV+="${scenario}"$'\t'"1"$'\t'"${rc}"$'\t'"${dur}"$'\t'"${limit_ms}"$'\t'"${note}"$'\n'
    if (( rc == 0 )); then
      log "[$idx/$total] $scenario 结束: rc=0, ${dur} ms（结论由 report.json 复核）"
    else
      log "[$idx/$total] $scenario 失败: rc=$rc（$note）, ${dur} ms"
      if [[ "$CI" -eq 1 && -f "$run_log" ]]; then
        tail -n 12 "$run_log" 2>/dev/null | sed 's/^/    /' >&2
      fi
    fi
    if [[ "$CI" -eq 0 && -f "$run_log" ]]; then
      sed 's/^/    /' "$run_log"
    fi
    if (( idx < total )); then
      sleep "$PACE_S" 2>/dev/null || true
    fi
  done

  # 成功（且未 --keep）时 run_chaos 已删除各场景 work 子目录，这里只 rmdir 空的临时根；
  # 失败/超时或 --keep 时保留 work 目录供排查。
  if [[ "$KEEP" -eq 0 ]]; then
    rmdir -- "$WORK_ROOT" 2>/dev/null || true
  fi
  if [[ -d "$WORK_ROOT" ]]; then
    WORK_KEPT=1
  else
    WORK_KEPT=0
  fi
  if [[ -n "$WORK_PARENT" && "$WORK_KEPT" -eq 0 ]]; then
    rmdir -- "$WORK_PARENT" 2>/dev/null || true
  fi

  RENDER_STATE="ran"
  RENDER_ERROR=""
  render_result
  return $?
}

main "$@"
exit $?
