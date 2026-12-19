#!/usr/bin/env bash
# =============================================================================
# scripts/demo/showcase_membership_boundaries.sh — 动态成员边界验证展示（4 个边界）
#
# 与 showcase_membership.sh（6 幕真实进程主流程，141 断言）互补：本脚本只聚焦
# “已知边界 / 拒绝路径”，每个边界都有真实执行证据：
#
#   1) capability_gate（自动测试）
#        gtest: membership_capability_test（4 例）
#        旧/缺能力声明的 join/status、缺 joint/snapshot_config 位、旧 envelope/版本被拒绝；
#        legacy join 与不可达/静态模式 learner 的 promote 在追加 CONFIG 条目前被拒。
#   2) config_fence（自动测试）
#        gtest: membership_recovery_test（2 例，--gtest_filter 只跑 FENCE/冲突两例）
#        缺 CONFIG 的 v2 快照在成员模式恢复时 snapshot_config_fence；
#        恢复出的 CONFIG 与 --peers 冲突（成员被移除 / 同 id 不同 endpoint）时 bootstrap_conflict。
#   3) pending_serial（自动测试）
#        gtest: membership_joint_test（2 例）+ membership_retire_test（1 例）
#        未完成 joint/simple 变更期间并发 promote/add-learner/remove/replace 返回
#        change_in_progress；lease 失效、Query/ReadIndex 被拒；提交完成后读写与下一次变更恢复；
#        remove 重复/未知 id 幂等（already_member），不新增日志条目。
#   4) id_reuse_reject（真实进程负例）
#        独立进程 bustub-replica（单 voter，--membership --peers <self>）+ 独立 raftctl：
#        add-learner 100 成功（rev2）；同 ID 改 endpoint → rc=1 replica_id_in_use，
#        配置/日志不变；同 ID 同 endpoint → rc=0 already_member=1（幂等）；
#        add-learner 0（自己）→ rc=1 cannot_add_self。
#
# 证据类型声明（不伪装成真实进程）：
#   - 步骤 1–3 是 gtest 自动测试：进程内 RaftNode/FakeRaftNode/SingleVoterLeader；
#     步骤 1 有真实 loopback socket RPC、步骤 2 有临时目录落盘 SnapshotStore，
#     但都不是独立 bustub-replica 进程 e2e。步骤 name / title / 输出明确标注“自动测试”。
#   - 仅步骤 4 是真实独立进程负例；它只证明上述拒绝/幂等语义，不表示支持 ID 重用、
#     原地改 endpoint、leader transfer、多 Raft 组或真实 S3（见 docs/动态成员变更.md §9）。
#
# 不编译、不修改仓库文件、不联网、不依赖 jq；运行临时文件只写 /var/tmp 与 --out。
# 退出码：0=PASS，1=FAIL（断言失败 / 命令超时 / --deadline 耗尽），2=参数或预检错误。
# --ci 时 stdout 只输出一行 JSON（schema=bustub-demo/membership-boundaries/1），
# 人类日志走 stderr，并写 <out>/demo.json、<out>/summary.md、<out>/logs/*.log。
# =============================================================================
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

if ! command -v python3 >/dev/null 2>&1; then
  echo "showcase_membership_boundaries: 缺少 python3，无法运行（请安装 python3 后重试）" >&2
  exit 2
fi

exec python3 - "$ROOT" "$@" <<'PY'
import datetime
import json
import os
import re
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import traceback
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(sys.argv[1])
RAW_ARGS = sys.argv[2:]
SCHEMA = "bustub-demo/membership-boundaries/1"
BOUNDARY_TOTAL = 4

USAGE = """用法: bash scripts/demo/showcase_membership_boundaries.sh [选项]

动态成员边界验证展示（4 个边界：3 个 gtest 自动测试 + 1 个真实进程负例）：
  1  capability_gate（自动测试）     capability gate：旧/缺能力声明拒绝 join/promote，且不落配置条目
  2  config_fence（自动测试）        CONFIG 快照 FENCE：缺 CONFIG 的 v2 快照 / bootstrap 与恢复 CONFIG 冲突拒绝启动
  3  pending_serial（自动测试）      pending 串行：change_in_progress、读路径/lease 拒绝、完成后恢复、幂等
  4  id_reuse_reject（真实进程负例） 同 ID 改 endpoint 拒绝（replica_id_in_use）、同 endpoint 幂等、不能加自己
与 showcase_membership.sh（6 幕真实进程主流程）互补。
注意：步骤 1–3 是 gtest 自动测试（进程内节点），不是独立进程 e2e；仅步骤 4 是独立进程负例。

选项:
  --ci                 无颜色；stdout 只输出一行 JSON（schema=bustub-demo/membership-boundaries/1），
                       人类输出走 stderr；同时写 <out>/demo.json、<out>/summary.md、<out>/logs/
  --out <dir>          输出目录（相对路径相对仓库根解析）；省略时写到
                       /var/tmp/bustub_demo_membership_boundaries.XXXXXX/out
  --deadline <秒>      总时长预算（正整数，默认 60；耗尽时剩余边界记为失败，退出码 1）
  --timeout <秒>       单条命令/单步等待超时（正整数，默认 15）
  --pace <秒>          边界之间停顿供讲解（非负数，默认 0.3；--ci 强制 0）
  --keep               成功也保留 /var/tmp 临时工作目录（含 replica 数据与节点日志）；失败总是保留
  --base-port <P>      兼容旧调用而接受但忽略（本脚本自动挑选空闲端口）
  --no-color           兼容旧调用而接受但忽略（输出默认无 ANSI 颜色）
  -h, --help           打印本帮助

环境变量:
  BUILD_DIR            构建目录（默认 <仓库>/build-linux）
  TEST_BIN_DIR         gtest 目录（默认 $BUILD_DIR/test）
  BIN_DIR              可执行文件目录（默认 $BUILD_DIR/bin；需要 bustub-replica、raftctl）

所需 gtest（默认 build-linux/test，缺失则退出 2 并给出构建提示）:
  membership_capability_test, membership_recovery_test,
  membership_joint_test, membership_retire_test
所需可执行文件（默认 build-linux/bin）:
  bustub-replica, raftctl

退出码: 0=全部 PASS | 1=有断言失败或超时/--deadline 耗尽 | 2=参数或预检错误

示例:
  bash scripts/demo/showcase_membership_boundaries.sh --ci --out /var/tmp/demo_membership_boundaries
  bash scripts/demo/showcase_membership_boundaries.sh --pace 1 --keep
  BUILD_DIR=/path/to/build-linux bash scripts/demo/showcase_membership_boundaries.sh --ci --out /var/tmp/mb
"""

# ── 参数解析 ────────────────────────────────────────────────────────────────
class ArgError(Exception):
    pass


CI = False
KEEP = False
PACE = 0.3
DEADLINE_S = 60
STEP_TIMEOUT = 15
OUT_ARG = None


def parse_args(argv):
    global CI, KEEP, PACE, DEADLINE_S, STEP_TIMEOUT, OUT_ARG
    deadline_raw = None
    timeout_raw = None
    pace_raw = None
    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg in ("-h", "--help"):
            sys.stdout.write(USAGE)
            raise SystemExit(0)
        if arg == "--ci":
            CI = True
            i += 1
            continue
        if arg == "--keep":
            KEEP = True
            i += 1
            continue
        if arg == "--no-color":
            i += 1
            continue
        handled = False
        for opt in ("--out", "--deadline", "--timeout", "--pace", "--base-port"):
            if arg == opt or arg.startswith(opt + "="):
                if arg == opt:
                    if i + 1 >= len(argv):
                        raise ArgError(f"{opt} 需要一个参数")
                    value = argv[i + 1]
                    i += 2
                else:
                    value = arg[len(opt) + 1:]
                    i += 1
                if value == "":
                    raise ArgError(f"{opt} 需要一个参数")
                if opt == "--out":
                    OUT_ARG = value
                elif opt == "--deadline":
                    deadline_raw = value
                elif opt == "--timeout":
                    timeout_raw = value
                elif opt == "--pace":
                    pace_raw = value
                elif opt == "--base-port":
                    if not value.isdigit():
                        raise ArgError(f"--base-port 必须是非负整数（收到 {value}）")
                    # 接受但忽略：本脚本使用临时空闲端口
                handled = True
                break
        if handled:
            continue
        raise ArgError(f"未知参数: {arg}")

    if deadline_raw is not None:
        if not deadline_raw.isdigit() or int(deadline_raw) < 1:
            raise ArgError(f"--deadline 必须是正整数秒（收到 {deadline_raw}）")
        DEADLINE_S = int(deadline_raw)
    if timeout_raw is not None:
        if not timeout_raw.isdigit() or int(timeout_raw) < 1:
            raise ArgError(f"--timeout 必须是正整数秒（收到 {timeout_raw}）")
        STEP_TIMEOUT = int(timeout_raw)
    if pace_raw is not None:
        if not re.fullmatch(r"[0-9]+(\.[0-9]+)?", pace_raw):
            raise ArgError(f"--pace 必须是非负数秒（收到 {pace_raw}）")
        PACE = float(pace_raw)
    if CI:
        PACE = 0.0


try:
    parse_args(RAW_ARGS)
except ArgError as exc:
    print(f"showcase_membership_boundaries: {exc}", file=sys.stderr)
    print("showcase_membership_boundaries: 使用 --help 查看用法", file=sys.stderr)
    sys.exit(2)


def env_path(name, default):
    raw = os.environ.get(name, "").strip()
    path = Path(raw) if raw else Path(default)
    if not path.is_absolute():
        path = ROOT / path
    return Path(os.path.normpath(str(path)))


BUILD_DIR = env_path("BUILD_DIR", ROOT / "build-linux")
TEST_BIN_DIR = env_path("TEST_BIN_DIR", BUILD_DIR / "test")
BIN_DIR = env_path("BIN_DIR", BUILD_DIR / "bin")

CAP = TEST_BIN_DIR / "membership_capability_test"
REC = TEST_BIN_DIR / "membership_recovery_test"
JOINT = TEST_BIN_DIR / "membership_joint_test"
RETIRE = TEST_BIN_DIR / "membership_retire_test"
REPLICA = BIN_DIR / "bustub-replica"
RAFTCTL = BIN_DIR / "raftctl"

CAP_CASES = [
    "MembershipCapabilityTest.MessagesRoundTripAndLegacyDecode",
    "MembershipCapabilityTest.JoinMessagesRoundTripAndLegacyAnnouncement",
    "MembershipCapabilityTest.EvaluationRejectsLegacyVersionBitsAndSnapshot",
    "MembershipCapabilityTest.LegacyJoinAndUnreachablePromoteAppendNoConfigEntry",
]
FENCE_CASES = [
    "MembershipRaftTest.SnapshotWithoutConfigFencesInMembershipMode",
    "MembershipRaftTest.BootstrapConflictWithSnapshotConfigFences",
]
JOINT_PENDING_CASES = [
    "MembershipRaftTest.PromotePendingConcurrencyJointGateAndCompletion",
    "MembershipRaftTest.ReadIndexAndLeaseRejectPendingSimpleChange",
]
RETIRE_PENDING_CASES = [
    "MembershipRetireTest.PendingRemoveReplacePromoteGateAndIdempotence",
]
CAP_FILTER = "MembershipCapabilityTest.*"
FENCE_FILTER = ":".join(FENCE_CASES)
JOINT_PENDING_FILTER = ":".join(JOINT_PENDING_CASES)
RETIRE_PENDING_FILTER = ":".join(RETIRE_PENDING_CASES)

BUILD_HINT = (
    'cmake --build ' + shlex.quote(str(BUILD_DIR)) +
    ' -j"$(nproc)" --target membership_capability_test membership_recovery_test '
    'membership_joint_test membership_retire_test bustub-replica raftctl'
)

LIMITATIONS = [
    "步骤 1–3 是 gtest 自动测试（进程内 RaftNode / FakeRaftNode / SingleVoterLeader），不是独立 "
    "bustub-replica 进程 e2e；步骤 1 仅使用真实 loopback socket RPC，步骤 2 使用临时目录落盘 "
    "SnapshotStore 与进程内恢复，均不等于多进程部署。",
    "步骤 4 是真实独立进程负例，只覆盖：同 ID 改 endpoint 被拒绝（replica_id_in_use）、同 ID 同 "
    "endpoint 幂等（already_member=1）、不能 add self（cannot_add_self）；不表示支持 ID 重用 / "
    "原地改 endpoint。",
    "未展示：capability gate 的混合版本滚动升级真进程、独立进程启动时的 CONFIG 快照/恢复 FENCE、"
    "真实多进程 pending 竞态时序、被移除节点 ID 重用、leader transfer、多 Raft 组、真实 S3、"
    "netns/网络分区。",
    "脚本 assertions 是脚本层断言（进程退出码、gtest OK 行、[  PASSED  ] 汇总、步骤 2 运行日志"
    "关键词、步骤 4 raftctl 输出与状态字段），不等于 gtest 内部 EXPECT/ASSERT 条数。",
    "本脚本只使用 127.0.0.1 与 IPv4 endpoint；不演示 IPv6 字面量 endpoint（docs/动态成员变更.md §9）。",
]

# ── 小工具 ──────────────────────────────────────────────────────────────────
def sanitize(value, limit=300):
    text = str(value).replace("\r", " ").replace("\n", " ").replace("\t", " ").strip()
    if len(text) > limit:
        text = text[: max(0, limit - 1)] + "…"
    return text


def emit(text=""):
    print(text, file=sys.stderr if CI else sys.stdout, flush=True)


def parse_gtest_list(text):
    cases = set()
    suite = None
    for raw in text.splitlines():
        line = raw.rstrip()
        if not line.strip():
            continue
        if not line[0].isspace():
            token = line.strip().split()[0]
            if token.endswith(".") and len(token) > 1:
                suite = token[:-1]
            else:
                suite = None
        elif suite:
            token = line.strip().split()[0]
            if token and not token.startswith("#"):
                cases.add(suite + "." + token)
    return cases


def preflight():
    """返回问题列表（空 = 通过）。"""
    problems = []
    if not hasattr(os, "uname") or os.uname().sysname != "Linux":
        sysname = os.uname().sysname if hasattr(os, "uname") else "non-POSIX"
        problems.append(f"本演示只支持 Linux / WSL2（当前 uname -s={sysname}）")
        return problems

    required = [
        (CAP, "membership_capability_test"),
        (REC, "membership_recovery_test"),
        (JOINT, "membership_joint_test"),
        (RETIRE, "membership_retire_test"),
        (REPLICA, "bustub-replica"),
        (RAFTCTL, "raftctl"),
    ]
    missing = []
    for path, _label in required:
        if not path.is_file() or not os.access(path, os.X_OK):
            missing.append(str(path))
    if missing:
        problems.append("缺少必需的可执行文件: " + ", ".join(missing))
        problems.append("构建提示: " + BUILD_HINT)
        return problems

    for binary, expected in [
        (CAP, CAP_CASES),
        (REC, FENCE_CASES),
        (JOINT, JOINT_PENDING_CASES),
        (RETIRE, RETIRE_PENDING_CASES),
    ]:
        try:
            proc = subprocess.run(
                [str(binary), "--gtest_list_tests"],
                cwd=str(ROOT),
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                errors="replace",
                timeout=15,
            )
        except Exception as exc:  # noqa: BLE001
            problems.append(f"无法列出 {binary.name} 的测试用例: {type(exc).__name__}: {exc}")
            continue
        if proc.returncode != 0:
            problems.append(
                f"{binary.name} --gtest_list_tests 失败 rc={proc.returncode}: "
                + sanitize((proc.stderr or proc.stdout), 200)
            )
            continue
        listed = parse_gtest_list(proc.stdout)
        missing_cases = [case for case in expected if case not in listed]
        if missing_cases:
            problems.append(
                f"{binary.name} 缺少期望用例: {', '.join(missing_cases)}（构建产物可能过旧，请重新构建）"
            )
    if problems:
        problems.append("构建提示: " + BUILD_HINT)
    return problems


_preflight_problems = preflight()
if _preflight_problems:
    for item in _preflight_problems:
        print(f"showcase_membership_boundaries: preflight: {item}", file=sys.stderr)
    sys.exit(2)

# ── 输出 / 工作目录 ─────────────────────────────────────────────────────────
EXPLICIT_OUT = OUT_ARG is not None
if EXPLICIT_OUT:
    raw_out = Path(os.path.expanduser(OUT_ARG))
    if not raw_out.is_absolute():
        raw_out = ROOT / raw_out
    OUT_DIR = Path(os.path.abspath(str(raw_out)))
    try:
        OUT_DIR.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        print(f"showcase_membership_boundaries: 无法创建 --out 目录 {OUT_DIR}: {exc}", file=sys.stderr)
        sys.exit(2)
else:
    OUT_DIR = None

_tmp_base = "/var/tmp" if os.access("/var/tmp", os.W_OK) else None
try:
    WORK_DIR = Path(tempfile.mkdtemp(prefix="bustub_demo_membership_boundaries.", dir=_tmp_base))
except OSError as exc:
    print(f"showcase_membership_boundaries: 无法创建临时工作目录: {exc}", file=sys.stderr)
    sys.exit(2)
LOGS_DIR = WORK_DIR / "logs"
TMP_DIR = WORK_DIR / "tmp"
LOGS_DIR.mkdir(parents=True, exist_ok=True)
TMP_DIR.mkdir(parents=True, exist_ok=True)
if OUT_DIR is None:
    OUT_DIR = WORK_DIR / "out"
    OUT_DIR.mkdir(parents=True, exist_ok=True)

STARTED_AT = datetime.datetime.now().astimezone().isoformat(timespec="seconds")
START_MONO = time.monotonic()

STEPS = []
FAILURES = []
ASSERT_TOTAL = 0
ASSERT_PASS = 0
TIMEOUT_FLAG = False


def remaining_s():
    return DEADLINE_S - (time.monotonic() - START_MONO)


def gtest_env():
    env = os.environ.copy()
    env["TMPDIR"] = str(TMP_DIR)
    return env


def run_cmd(args, timeout_s, cwd=None, env=None):
    global TIMEOUT_FLAG
    argv = [str(a) for a in args]
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            argv,
            cwd=str(cwd or ROOT),
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            errors="replace",
            timeout=max(0.05, float(timeout_s)),
        )
        return {
            "rc": proc.returncode,
            "stdout": proc.stdout or "",
            "stderr": proc.stderr or "",
            "timed_out": False,
            "duration_ms": int((time.monotonic() - t0) * 1000),
        }
    except subprocess.TimeoutExpired as exc:
        TIMEOUT_FLAG = True
        out = exc.stdout or ""
        err = exc.stderr or ""
        if isinstance(out, bytes):
            out = out.decode("utf-8", "replace")
        if isinstance(err, bytes):
            err = err.decode("utf-8", "replace")
        return {
            "rc": 124,
            "stdout": out,
            "stderr": err + f"\n[timeout after {timeout_s:.2f}s]",
            "timed_out": True,
            "duration_ms": int((time.monotonic() - t0) * 1000),
        }
    except OSError as exc:
        return {
            "rc": 127,
            "stdout": "",
            "stderr": f"[spawn failed: {exc}]",
            "timed_out": False,
            "duration_ms": int((time.monotonic() - t0) * 1000),
        }


# ── 步骤 / 断言记录 ─────────────────────────────────────────────────────────
class Step:
    def __init__(self, sid, key, name, title, evidence_type, evidence_label):
        self.sid = sid
        self.key = key
        self.name = name
        self.title = title
        self.evidence_type = evidence_type
        self.evidence_label = evidence_label
        self.ok = True
        self.assertions = []
        self.observations = {}
        self.test_cases = []
        self.extra = {}
        self.evidence = ""
        self.chunks = []
        self.log_rel = f"logs/step{sid}_{key}.log"
        self.log_path = LOGS_DIR / f"step{sid}_{key}.log"
        self.t0 = time.monotonic()
        self.duration_ms = 0

    def start(self):
        emit("")
        emit(f"[{self.sid}/{BOUNDARY_TOTAL}] {self.name} — {self.title}")
        emit(f"    证据类型: {self.evidence_label}")

    def log(self, text=""):
        self.chunks.append(str(text))

    def obs(self, key, value):
        self.observations[key] = str(value)

    def check(self, name, ok, expected, actual):
        global ASSERT_TOTAL, ASSERT_PASS
        ok = bool(ok)
        ASSERT_TOTAL += 1
        entry = {
            "name": name,
            "ok": ok,
            "expected": sanitize(expected, 240),
            "actual": sanitize(actual, 240),
        }
        self.assertions.append(entry)
        if ok:
            ASSERT_PASS += 1
            emit(f"    PASS {name}: {entry['actual']}")
        else:
            self.ok = False
            FAILURES.append({
                "step": self.sid,
                "step_key": self.key,
                "step_name": self.name,
                "assertion": name,
                "expected": entry["expected"],
                "actual": entry["actual"],
            })
            emit(f"    FAIL {name}: expected={entry['expected']} actual={entry['actual']}")
        return ok

    def finish(self):
        global TIMEOUT_FLAG
        self.duration_ms = int((time.monotonic() - self.t0) * 1000)
        try:
            self.log_path.write_text("\n".join(self.chunks).rstrip() + "\n", encoding="utf-8")
        except OSError as exc:
            print(f"warning: 无法写日志 {self.log_path}: {exc}", file=sys.stderr)
        passed = sum(1 for a in self.assertions if a["ok"])
        cases_passed = sum(1 for c in self.test_cases if c.get("ok"))
        doc = {
            "id": self.sid,
            "key": self.key,
            "name": self.name,
            "title": self.title,
            "ok": self.ok,
            "evidence_type": self.evidence_type,
            "evidence_label": self.evidence_label,
            "duration_ms": self.duration_ms,
            "assertions_passed": passed,
            "assertions_total": len(self.assertions),
            "assertions": self.assertions,
            "observations": self.observations,
            "test_cases_passed": cases_passed,
            "test_cases_total": len(self.test_cases),
            "test_cases": self.test_cases,
            "evidence": sanitize(self.evidence, 600),
            "log": self.log_rel,
        }
        if self.extra:
            doc.update(self.extra)
        STEPS.append(doc)
        emit(
            f"    结论: {'PASS' if self.ok else 'FAIL'}  断言 {passed}/{len(self.assertions)}  "
            f"耗时 {self.duration_ms}ms  日志 {self.log_rel}"
        )
        return doc


def deadline_ok(step):
    global TIMEOUT_FLAG
    rem = remaining_s()
    if rem <= 0.05:
        TIMEOUT_FLAG = True
        step.check(
            "deadline_budget",
            False,
            f"进入边界前剩余时间 > 0（--deadline {DEADLINE_S}s）",
            f"remaining={rem:.2f}s",
        )
        step.obs("skipped", "deadline_exceeded")
        return False
    return True


OK_RE = re.compile(r"^\[\s*OK\s*\]\s+(\S+)\s+\((\d+)\s+ms\)\s*$")
SKIP_RE = re.compile(r"^\[\s*SKIPPED\s*\]\s+(\S+)")
FAIL_RE = re.compile(r"^\[\s*FAILED\s*\]\s+(\S+)")


def passed_line(n):
    return f"[  PASSED  ] {n} test" + ("" if n == 1 else "s") + "."


def run_gtest_boundary(step, binary, gtest_filter, expected_cases):
    """运行一个 gtest 过滤集合并记录脚本层断言；返回 run_cmd 结果（或 None=deadline）。"""
    global TIMEOUT_FLAG
    args = [str(binary), "--gtest_color=no", f"--gtest_filter={gtest_filter}"]
    rem = remaining_s()
    if rem <= 0.05:
        TIMEOUT_FLAG = True
        step.check("command_budget", False, "进入命令前剩余时间 > 0", f"remaining={rem:.2f}s")
        return None
    budget = max(0.2, min(float(STEP_TIMEOUT), rem))
    res = run_cmd(args, budget, env=gtest_env())
    if res["timed_out"]:
        TIMEOUT_FLAG = True

    step.log("=" * 72)
    step.log("$ " + " ".join(shlex.quote(a) for a in args))
    step.log(f"[rc={res['rc']} timed_out={res['timed_out']} duration_ms={res['duration_ms']} timeout_budget={budget:.2f}s]")
    step.log("--- stdout ---")
    step.log(res["stdout"].rstrip())
    step.log("--- stderr ---")
    step.log(res["stderr"].rstrip())

    stdout = res["stdout"]
    for line in stdout.splitlines():
        text = line.strip()
        if (
            text.startswith("[ RUN")
            or text.startswith("[       OK")
            or text.startswith("[  PASSED")
            or text.startswith("[  FAILED")
            or text.startswith("[  SKIPPED")
            or "event=recovery_fence" in text
        ):
            emit("    │ " + sanitize(text, 210))

    ok_map = {}
    fail_cases = []
    skip_cases = []
    summary_line = ""
    for line in stdout.splitlines():
        text = line.strip()
        match = OK_RE.match(text)
        if match:
            ok_map[match.group(1)] = int(match.group(2))
            continue
        match = SKIP_RE.match(text)
        if match:
            skip_cases.append(match.group(1))
            continue
        match = FAIL_RE.match(text)
        if match and "." in match.group(1):
            fail_cases.append(match.group(1))
            continue
        if text.startswith("[  PASSED  ]"):
            summary_line = text

    step.check(
        "gtest_rc_zero",
        res["rc"] == 0,
        "rc=0",
        f"rc={res['rc']}" + (" (timeout)" if res["timed_out"] else ""),
    )
    for case in expected_cases:
        case_ok = case in ok_map
        step.test_cases.append({
            "name": case,
            "ok": case_ok,
            "duration_ms": ok_map.get(case, 0),
        })
        step.check(
            f"case_ok:{case}",
            case_ok,
            "OK",
            f"OK ({ok_map[case]} ms)" if case_ok else "未通过/未运行",
        )
    step.check(
        "gtest_no_failed",
        "[  FAILED  ]" not in stdout and not fail_cases and not res["timed_out"],
        "0 failed",
        f"failed={','.join(fail_cases) or '0'}" + (" timeout" if res["timed_out"] else ""),
    )
    step.check(
        "gtest_no_skipped",
        "[  SKIPPED ]" not in stdout and not skip_cases,
        "0 skipped",
        f"skipped={','.join(skip_cases) or '0'}",
    )
    expected_line = passed_line(len(expected_cases))
    step.check(
        "gtest_passed_summary",
        expected_line in stdout,
        expected_line,
        summary_line or "未找到 [  PASSED  ] 行",
    )
    return res


# ── 边界 1：capability gate（自动测试）──────────────────────────────────────
def boundary_capability(step):
    step.obs("evidence_type", "gtest_auto_test")
    step.obs("note", "自动测试，不是真实进程 e2e；进程内 RaftNode + 真实 loopback socket（DynamicTcpTransport / 静态 ReplicaServer）")
    step.obs("gtest_binary", str(CAP))
    step.obs("gtest_filter", CAP_FILTER)
    step.obs("cases_expected", "4")
    step.obs(
        "semantics",
        "legacy status/JoinRequest（无能力声明）、缺 joint/snapshot_config 能力位、旧 snapshot_envelope_version、"
        "不兼容 protocol_version 均被拒绝；legacy join 与不可达/静态模式 learner 的 promote 在追加 CONFIG 条目前被拒"
        "（revision/index/log 不变，error 含 membership_capability_unavailable）",
    )
    res = run_gtest_boundary(step, CAP, CAP_FILTER, CAP_CASES)
    if res is None:
        step.evidence = "未执行：--deadline 耗尽"
        return
    step.obs("gtest_rc", str(res["rc"]))
    cases_ok = sum(1 for c in step.test_cases if c["ok"])
    step.obs("runtime_outcome", f"{cases_ok}/{len(CAP_CASES)} 用例 OK，rc={res['rc']}")
    step.evidence = (
        f"gtest membership_capability_test：{cases_ok}/{len(CAP_CASES)} 用例 OK，rc={res['rc']}；"
        "覆盖 legacy join/status、能力位缺失、旧 envelope/版本、不可达与静态 ReplicaServer learner 的 promote 门禁"
        "（均不落 CONFIG 条目）"
    )


# ── 边界 2：CONFIG 快照 FENCE / bootstrap 冲突（自动测试）───────────────────
def boundary_config_fence(step):
    step.obs("evidence_type", "gtest_auto_test")
    step.obs("note", "自动测试，不是真实进程 e2e；进程内 RaftNode + 临时目录落盘 SnapshotStore/恢复（TMPDIR 指向本次工作目录）")
    step.obs("gtest_binary", str(REC))
    step.obs("gtest_filter", FENCE_FILTER)
    step.obs("cases_expected", "2")
    step.obs(
        "semantics",
        "SnapshotWithoutConfigFencesInMembershipMode：成员模式恢复不带 CONFIG 的 legacy v2 快照 → RecoverFromWal=false，"
        "错误/日志含 snapshot_config_fence；BootstrapConflictWithSnapshotConfigFences：恢复出的 CONFIG（c_new voters {1,2,100}）"
        "与 --peers 冲突（缺 voter 0 / 保留 voter 1 的 endpoint 不同）→ bootstrap_conflict；一致子集 {1,2} 被接受（revision=3）",
    )
    res = run_gtest_boundary(step, REC, FENCE_FILTER, FENCE_CASES)
    if res is None:
        step.evidence = "未执行：--deadline 耗尽"
        return
    combined = res["stdout"] + "\n" + res["stderr"]
    fence_events = sum(1 for line in combined.splitlines() if "event=recovery_fence" in line)
    step.obs("gtest_rc", str(res["rc"]))
    step.obs("recovery_fence_events", str(fence_events))
    step.obs(
        "observed_runtime_reasons",
        "snapshot_config_fence: membership mode requires a CONFIG-carrying snapshot (legacy v2 snapshot without CONFIG rejected) | "
        "bootstrap_conflict: bootstrap member 0 is absent from the recovered config | "
        "bootstrap_conflict: endpoint mismatch for bootstrap member 1",
    )
    step.check(
        "runtime_log_snapshot_config_fence",
        "snapshot_config_fence" in combined,
        "运行日志含 snapshot_config_fence",
        "present" if "snapshot_config_fence" in combined else "missing",
    )
    step.check(
        "runtime_log_bootstrap_conflict_absent_member",
        "bootstrap_conflict: bootstrap member 0 is absent from the recovered config" in combined,
        "运行日志含 bootstrap_conflict: bootstrap member 0 is absent from the recovered config",
        "present" if "bootstrap member 0 is absent from the recovered config" in combined else "missing",
    )
    step.check(
        "runtime_log_bootstrap_conflict_endpoint_mismatch",
        "bootstrap_conflict: endpoint mismatch for bootstrap member 1" in combined,
        "运行日志含 bootstrap_conflict: endpoint mismatch for bootstrap member 1",
        "present" if "endpoint mismatch for bootstrap member 1" in combined else "missing",
    )
    step.check(
        "runtime_log_recovery_fence_event_count",
        fence_events == 3,
        "3（snapshot_config_fence×1 + bootstrap_conflict×2）",
        str(fence_events),
    )
    step.obs("accepted_consistent_subset", "用例内断言：与恢复 CONFIG 一致的 {1,2} bootstrap 子集被接受（revision=3, retired=false）")
    cases_ok = sum(1 for c in step.test_cases if c["ok"])
    step.evidence = (
        f"gtest membership_recovery_test：{cases_ok}/{len(FENCE_CASES)} 用例 OK，rc={res['rc']}；"
        f"运行日志出现 {fence_events} 次 recovery_fence（snapshot_config_fence×1、bootstrap_conflict×2）"
    )


# ── 边界 3：pending 串行 / 读路径拒绝（自动测试）────────────────────────────
def boundary_pending(step):
    step.obs("evidence_type", "gtest_auto_test")
    step.obs("note", "自动测试，不是真实进程 e2e；两组均用进程内 FakeRaftNode 驱动 RaftNode 状态机/租约/Query")
    step.obs("gtest_binary_joint", str(JOINT))
    step.obs("gtest_filter_joint", JOINT_PENDING_FILTER)
    step.obs("cases_expected_joint", "2")
    step.obs("gtest_binary_retire", str(RETIRE))
    step.obs("gtest_filter_retire", RETIRE_PENDING_FILTER)
    step.obs("cases_expected_retire", "1")
    step.obs(
        "semantics",
        "未完成 joint/simple 配置变更（latest 已追加但未提交）期间：lease 失效、Query/ReadIndex 失败（read_index=-1）；"
        "并发 promote/add-learner/remove/replace 返回 change_in_progress。提交完成后恢复 stable simple、读写与 lease 可用；"
        "重复/未知 id 的 remove 幂等（success=true, already_member=true, revision 不变、log_last_index 不增）",
    )
    res_joint = run_gtest_boundary(step, JOINT, JOINT_PENDING_FILTER, JOINT_PENDING_CASES)
    res_retire = run_gtest_boundary(step, RETIRE, RETIRE_PENDING_FILTER, RETIRE_PENDING_CASES)
    if res_joint is None and res_retire is None:
        step.evidence = "未执行：--deadline 耗尽"
        return
    step.obs("gtest_rc_joint", str(res_joint["rc"]) if res_joint is not None else "not_run")
    step.obs("gtest_rc_retire", str(res_retire["rc"]) if res_retire is not None else "not_run")
    cases_ok = sum(1 for c in step.test_cases if c["ok"])
    total_cases = len(JOINT_PENDING_CASES) + len(RETIRE_PENDING_CASES)
    step.obs("runtime_outcome", f"{cases_ok}/{total_cases} 用例 OK")
    step.evidence = (
        f"gtest membership_joint_test（2 例，rc={res_joint['rc'] if res_joint else 'not_run'}）+ "
        f"membership_retire_test（1 例，rc={res_retire['rc'] if res_retire else 'not_run'}）："
        f"{cases_ok}/{total_cases} 用例 OK；pending joint/simple 期间 change_in_progress、lease/读路径拒绝，"
        "完成后恢复、remove 幂等"
    )


# ── 边界 4：ID 冲突 / 同 ID 改 endpoint 拒绝（真实进程负例）─────────────────
def pick_free_ports(n):
    socks = []
    ports = []
    try:
        for _ in range(n):
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind(("127.0.0.1", 0))
            socks.append(sock)
            ports.append(sock.getsockname()[1])
        if len(set(ports)) != n:
            raise RuntimeError("pick_free_ports got duplicate ports")
        return ports
    finally:
        for sock in socks:
            try:
                sock.close()
            except OSError:
                pass


def find_member(status, member_id):
    for member in ((status or {}).get("latest") or {}).get("members", []):
        if isinstance(member, dict) and member.get("id") == member_id:
            return member
    return None


def member_endpoint(status, member_id):
    member = find_member(status, member_id)
    if not member:
        return "<missing>"
    return f"{member.get('host')}:{member.get('port')}"


def boundary_id_reuse(step):
    step.obs("evidence_type", "real_process_negative")
    step.obs(
        "note",
        "真实独立进程负例；仅验证同 ID 改 endpoint 被拒绝、同 endpoint 幂等、不能 add self；"
        "不表示支持 ID 重用 / 原地改 endpoint / leader transfer / 多 Raft 组",
    )
    ports = pick_free_ports(4)
    p_raft, p_metrics, p_good, p_other = ports
    token = "demo-membership-boundaries-token"
    run_dir = WORK_DIR / "run" / "node0"
    run_dir.mkdir(parents=True, exist_ok=True)
    node_log_path = LOGS_DIR / f"step{step.sid}_replica_node0.log"
    endpoint = f"127.0.0.1:{p_raft}"
    good_ep = f"127.0.0.1:{p_good}"
    other_ep = f"127.0.0.1:{p_other}"
    replica_args = [
        str(REPLICA),
        "--membership",
        "--id", "0",
        "--port", str(p_raft),
        "--peers", str(p_raft),
        "--advertise-host", "127.0.0.1",
        "--auth-token", token,
        "--db", str(run_dir / "bustub.db"),
        "--raft-data", str(run_dir / "raft"),
        "--snapshot-dir", str(run_dir / "snap"),
        "--hard-state", str(run_dir / "hs.bin"),
        "--metrics-port", str(p_metrics),
        "--serve",
        "--wait-ms", "500",
    ]

    step.obs("topology", f"单 voter id=0（--membership --peers {p_raft}，独立进程）；raft={endpoint} metrics=127.0.0.1:{p_metrics}")
    step.obs("process_entry", f"{REPLICA}（独立进程）+ {RAFTCTL}（独立进程）")
    step.obs("learner_100_endpoint", good_ep)
    step.extra["extra_logs"] = [f"logs/step{step.sid}_replica_node0.log"]

    proc = None
    node_log = None
    try:
        node_log = open(node_log_path, "w", encoding="utf-8")
        step.log("=" * 72)
        step.log("$ " + " ".join(shlex.quote(a) for a in replica_args))
        proc = subprocess.Popen(
            replica_args,
            cwd=str(ROOT),
            stdin=subprocess.DEVNULL,
            stdout=node_log,
            stderr=subprocess.STDOUT,
            text=True,
        )

        ready = False
        last_ready = "no_response"
        wait_until = time.monotonic() + max(0.2, min(float(STEP_TIMEOUT), max(0.1, remaining_s())))
        while time.monotonic() < wait_until:
            exit_code = proc.poll()
            if exit_code is not None:
                last_ready = f"process_exited_rc={exit_code}"
                break
            try:
                with urllib.request.urlopen(f"http://127.0.0.1:{p_metrics}/readyz", timeout=0.5) as resp:
                    last_ready = f"http={resp.status}"
                    if resp.status == 200:
                        ready = True
                        break
            except Exception as exc:  # noqa: BLE001
                last_ready = type(exc).__name__
            time.sleep(0.1)
        step.obs("readyz", f"ready={ready} ({last_ready})")
        step.check("replica_readyz_200", ready, "HTTP 200", last_ready)

        if ready:
            _id_reuse_checks(step, proc, endpoint, token, good_ep, other_ep)
        else:
            step.evidence = f"真实进程负例未完成：bustub-replica /readyz 未就绪（{last_ready}）"
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    pass
        if node_log is not None:
            try:
                node_log.flush()
                node_log.close()
            except OSError:
                pass

    if proc is not None:
        stopped = proc.poll() is not None
        step.check(
            "replica_stopped_no_residual",
            stopped,
            "bustub-replica 进程已退出（无残留）",
            f"exited rc={proc.returncode}" if stopped else "still running",
        )
        try:
            node_text = node_log_path.read_text(encoding="utf-8", errors="replace")
            step.log("--- replica node log ---")
            step.log(node_text.rstrip())
        except OSError:
            pass


def _id_reuse_checks(step, proc, endpoint, token, good_ep, other_ep):
    global TIMEOUT_FLAG

    def raftctl(extra, tmo=None):
        args = [str(RAFTCTL), "--endpoint", endpoint, "--auth-token", token] + [str(a) for a in extra]
        rem = remaining_s()
        if rem <= 0.02:
            TIMEOUT_FLAG = True
            return {
                "rc": 124,
                "stdout": "",
                "stderr": "[deadline exhausted before command]",
                "timed_out": True,
                "duration_ms": 0,
            }
        budget = max(0.2, min(float(STEP_TIMEOUT if tmo is None else tmo), rem))
        res = run_cmd(args, budget)
        if res["timed_out"]:
            TIMEOUT_FLAG = True
        step.log("$ " + " ".join(shlex.quote(a) for a in args))
        step.log(f"[rc={res['rc']} timed_out={res['timed_out']} duration_ms={res['duration_ms']} timeout_budget={budget:.2f}s]")
        step.log("stdout: " + res["stdout"].strip())
        step.log("stderr: " + res["stderr"].strip())
        return res

    def raft_timeout_ms():
        rem_ms = remaining_s() * 1000.0
        value = min(STEP_TIMEOUT * 1000.0 - 250.0, rem_ms - 250.0)
        return str(int(max(500.0, value)))

    def parse_status(res):
        if not res or res["rc"] != 0:
            return None
        for line in res["stdout"].splitlines():
            text = line.strip()
            if not text.startswith("{"):
                continue
            try:
                obj = json.loads(text)
            except Exception:  # noqa: BLE001
                continue
            if isinstance(obj, dict) and obj.get("membership_enabled") is True:
                return obj
        return None

    def fetch_status(tries=1):
        status = None
        last_res = None
        deadline = time.monotonic() + max(0.2, min(float(STEP_TIMEOUT), max(0.1, remaining_s())))
        for _ in range(max(1, tries)):
            last_res = raftctl(["--membership", "--json"], tmo=min(3.0, max(0.3, remaining_s())))
            status = parse_status(last_res)
            if status is not None and status.get("role") == 2:
                return status, last_res
            if time.monotonic() >= deadline:
                break
            time.sleep(0.1)
        return status, last_res

    def cfg_brief(status):
        status = status or {}
        latest = status.get("latest") or {}
        committed = status.get("committed") or {}
        applied = status.get("applied") or {}
        return (
            f"phase={status.get('phase')} role={status.get('role')} voters={latest.get('voters')} "
            f"learners={latest.get('learners')} revision={latest.get('revision')}/"
            f"{committed.get('revision')}/{applied.get('revision')} "
            f"learner100_endpoint={member_endpoint(status, 100)} "
            f"log_last_index={status.get('log_last_index')} has_pending_config={status.get('has_pending_config')}"
        )

    # 1) 初始状态：单 voter 0，simple，rev1
    st0, _ = fetch_status(tries=20)
    init = st0 or {}
    lat0 = init.get("latest") or {}
    step.obs("initial_config", cfg_brief(st0))
    step.check(
        "initial_phase_simple_voters_0",
        init.get("phase") == "simple"
        and init.get("role") == 2
        and lat0.get("voters") == [0]
        and lat0.get("learners") == [],
        "phase=simple role=2 voters=[0] learners=[]",
        f"phase={init.get('phase')} role={init.get('role')} voters={lat0.get('voters')} learners={lat0.get('learners')}",
    )
    step.check(
        "initial_revision_1_no_pending",
        lat0.get("revision") == 1 and init.get("has_pending_config") is False,
        "revision=1 has_pending_config=false",
        f"revision={lat0.get('revision')} has_pending_config={init.get('has_pending_config')}",
    )
    if st0 is None:
        step.obs("aborted", "initial membership status unavailable")
        step.evidence = "真实进程负例未完成：无法取得初始 membership 状态"
        return

    # 2) add-learner 100（真实 RPC 成功，rev2）
    res_add = raftctl([
        "--add-learner", "100",
        "--learner-endpoint", good_ep,
        "--wait-change",
        "--timeout-ms", raft_timeout_ms(),
    ])
    out_add = res_add["stdout"]
    step.obs(
        "add_learner_100",
        f"rc={res_add['rc']} stdout={sanitize(out_add, 200)} stderr={sanitize(res_add['stderr'], 160)}",
    )
    step.check(
        "add_learner_100_rc_zero",
        res_add["rc"] == 0,
        "rc=0",
        f"rc={res_add['rc']}" + (" (timeout)" if res_add["timed_out"] else "") + f" stderr={sanitize(res_add['stderr'], 160)}",
    )
    step.check(
        "add_learner_100_output_id_100_rev2",
        "add-learner ok id=100 revision=2" in out_add and "already_member=0" in out_add,
        "stdout 含 add-learner ok id=100 revision=2 且 already_member=0",
        sanitize(out_add.replace("\n", " | "), 200) or "<empty>",
    )
    step.check(
        "add_learner_100_committed_rev2",
        "change committed revision=2" in out_add,
        "change committed revision=2",
        "present" if "change committed revision=2" in out_add else "missing",
    )

    st1, _ = fetch_status()
    s1 = st1 or {}
    lat1 = s1.get("latest") or {}
    com1 = s1.get("committed") or {}
    app1 = s1.get("applied") or {}
    m100 = find_member(s1, 100)
    step.obs("after_add", cfg_brief(s1))
    step.check(
        "status_after_add_learners_100",
        s1.get("phase") == "simple" and lat1.get("voters") == [0] and lat1.get("learners") == [100],
        "phase=simple voters=[0] learners=[100]",
        f"phase={s1.get('phase')} voters={lat1.get('voters')} learners={lat1.get('learners')}",
    )
    step.check(
        "status_after_add_revision_2_all_views",
        lat1.get("revision") == 2 and com1.get("revision") == 2 and app1.get("revision") == 2,
        "latest/committed/applied revision=2",
        f"latest={lat1.get('revision')} committed={com1.get('revision')} applied={app1.get('revision')}",
    )
    step.check(
        "status_after_add_endpoint",
        bool(m100) and m100.get("role") == "learner" and m100.get("host") == "127.0.0.1" and m100.get("port") == int(good_ep.rsplit(":", 1)[1]),
        f"id=100 role=learner endpoint={good_ep}",
        f"id=100 role={m100.get('role') if m100 else None} endpoint={member_endpoint(s1, 100)}",
    )
    step.check(
        "status_after_add_no_pending",
        s1.get("has_pending_config") is False,
        "has_pending_config=false",
        f"has_pending_config={s1.get('has_pending_config')}",
    )
    l2 = s1.get("log_last_index")

    # 3) 同 ID 改 endpoint：必须拒绝 replica_id_in_use，且状态/日志不变
    res_bad = raftctl([
        "--add-learner", "100",
        "--learner-endpoint", other_ep,
        "--timeout-ms", raft_timeout_ms(),
    ])
    step.obs(
        "change_endpoint_negative",
        f"rc={res_bad['rc']} stdout={sanitize(res_bad['stdout'], 160)} stderr={sanitize(res_bad['stderr'], 200)}",
    )
    step.check(
        "change_endpoint_rc_nonzero",
        res_bad["rc"] == 1,
        "rc=1（拒绝）",
        f"rc={res_bad['rc']}" + (" (timeout)" if res_bad["timed_out"] else ""),
    )
    step.check(
        "change_endpoint_error_replica_id_in_use",
        "add-learner failed: replica_id_in_use" in res_bad["stderr"],
        "stderr 含 add-learner failed: replica_id_in_use",
        sanitize(res_bad["stderr"], 200) or "<empty>",
    )

    st2, _ = fetch_status()
    s2 = st2 or {}
    lat2 = s2.get("latest") or {}
    m100_2 = find_member(s2, 100)
    good_port = int(good_ep.rsplit(":", 1)[1])
    step.obs("after_reject", cfg_brief(s2))
    config_preserved = (
        s2.get("phase") == "simple"
        and lat2.get("voters") == [0]
        and lat2.get("learners") == [100]
        and lat2.get("revision") == 2
        and s2.get("has_pending_config") is False
        and bool(m100_2)
        and m100_2.get("host") == "127.0.0.1"
        and m100_2.get("port") == good_port
    )
    step.check(
        "status_after_reject_config_preserved",
        config_preserved,
        f"phase=simple voters=[0] learners=[100] revision=2 endpoint={good_ep} has_pending_config=false",
        cfg_brief(s2),
    )
    step.check(
        "status_after_reject_log_not_appended",
        l2 is not None and s2.get("log_last_index") == l2,
        f"log_last_index={l2}（不变）",
        f"log_last_index={s2.get('log_last_index')}",
    )

    # 4) 同 ID 同 endpoint：幂等 already_member=1，不产生新 revision
    res_same = raftctl([
        "--add-learner", "100",
        "--learner-endpoint", good_ep,
        "--timeout-ms", raft_timeout_ms(),
    ])
    out_same = res_same["stdout"]
    step.obs(
        "same_endpoint_readd",
        f"rc={res_same['rc']} stdout={sanitize(out_same, 200)} stderr={sanitize(res_same['stderr'], 160)}",
    )
    step.check(
        "same_endpoint_readd_rc_zero",
        res_same["rc"] == 0,
        "rc=0（幂等）",
        f"rc={res_same['rc']}" + (" (timeout)" if res_same["timed_out"] else ""),
    )
    step.check(
        "same_endpoint_readd_already_member_rev2",
        "id=100" in out_same and "revision=2" in out_same and "already_member=1" in out_same,
        "stdout 含 add-learner ok id=100 revision=2 且 already_member=1",
        sanitize(out_same.replace("\n", " | "), 200) or "<empty>",
    )

    # 5) add-learner 0（自己）：拒绝 cannot_add_self
    res_self = raftctl([
        "--add-learner", "0",
        "--learner-endpoint", other_ep,
        "--timeout-ms", raft_timeout_ms(),
    ])
    step.obs(
        "add_self_negative",
        f"rc={res_self['rc']} stdout={sanitize(res_self['stdout'], 160)} stderr={sanitize(res_self['stderr'], 200)}",
    )
    step.check(
        "add_self_rc_nonzero",
        res_self["rc"] == 1,
        "rc=1（拒绝）",
        f"rc={res_self['rc']}" + (" (timeout)" if res_self["timed_out"] else ""),
    )
    step.check(
        "add_self_error_cannot_add_self",
        "add-learner failed: cannot_add_self" in res_self["stderr"],
        "stderr 含 add-learner failed: cannot_add_self",
        sanitize(res_self["stderr"], 200) or "<empty>",
    )

    # 6) 最终状态：仍 stable simple rev2，learner 100 endpoint 未变，日志未增
    st3, _ = fetch_status()
    s3 = st3 or {}
    lat3 = s3.get("latest") or {}
    m100_3 = find_member(s3, 100)
    step.obs("final_config", cfg_brief(s3))
    final_preserved = (
        s3.get("phase") == "simple"
        and lat3.get("voters") == [0]
        and lat3.get("learners") == [100]
        and lat3.get("revision") == 2
        and s3.get("has_pending_config") is False
        and bool(m100_3)
        and m100_3.get("role") == "learner"
        and m100_3.get("host") == "127.0.0.1"
        and m100_3.get("port") == good_port
        and l2 is not None
        and s3.get("log_last_index") == l2
    )
    step.check(
        "final_status_preserved",
        final_preserved,
        f"phase=simple voters=[0] learners=[100] revision=2 endpoint={good_ep} log_last_index={l2} has_pending_config=false",
        cfg_brief(s3),
    )
    step.evidence = (
        f"真实进程：bustub-replica 单 voter readyz=200；add-learner 100 成功（rev2，already_member=0）；"
        f"同 ID 改 endpoint → rc={res_bad['rc']} replica_id_in_use，配置/日志不变；"
        f"同 ID 同 endpoint → rc={res_same['rc']} already_member=1；"
        f"add-learner 0 → rc={res_self['rc']} cannot_add_self"
    )


# ── 主流程：依次执行 4 个边界 ────────────────────────────────────────────────
BOUNDARIES = [
    {
        "sid": 1,
        "key": "capability_gate",
        "name": "capability_gate（自动测试）",
        "title": "capability gate：旧/缺能力声明的 join/promote 被拒绝且不落 CONFIG 条目（自动测试）",
        "etype": "gtest_auto_test",
        "elabel": "自动测试（gtest：进程内 RaftNode/SingleVoterLeader + 真实 loopback socket RPC；不是独立 bustub-replica 进程 e2e）",
        "fn": boundary_capability,
    },
    {
        "sid": 2,
        "key": "config_fence",
        "name": "config_fence（自动测试）",
        "title": "CONFIG 快照 FENCE：缺 CONFIG 的 v2 快照 / bootstrap 与恢复 CONFIG 冲突拒绝启动（自动测试）",
        "etype": "gtest_auto_test",
        "elabel": "自动测试（gtest：进程内 RaftNode + 临时目录落盘 SnapshotStore/恢复；不是独立 bustub-replica 进程 e2e）",
        "fn": boundary_config_fence,
    },
    {
        "sid": 3,
        "key": "pending_serial",
        "name": "pending_serial（自动测试）",
        "title": "pending 串行：未完成变更期间 change_in_progress、读路径/lease 拒绝、完成后恢复（自动测试）",
        "etype": "gtest_auto_test",
        "elabel": "自动测试（gtest：进程内 FakeRaftNode 驱动状态机/租约/Query；不是独立 bustub-replica 进程 e2e）",
        "fn": boundary_pending,
    },
    {
        "sid": 4,
        "key": "id_reuse_reject",
        "name": "id_reuse_reject（真实进程负例）",
        "title": "ID 冲突/同 ID 改 endpoint 拒绝：单 voter bustub-replica + raftctl --add-learner（真实进程负例）",
        "etype": "real_process_negative",
        "elabel": "真实进程（独立 bustub-replica 单 voter + 独立 raftctl 客户端，真实 TCP RPC 与 /readyz HTTP）",
        "fn": boundary_id_reuse,
    },
]


def on_signal(signum, _frame):
    raise SystemExit(128 + signum)


for _sig in (signal.SIGTERM, signal.SIGINT):
    try:
        signal.signal(_sig, on_signal)
    except (ValueError, OSError):
        pass


def run_all():
    for spec in BOUNDARIES:
        step = Step(spec["sid"], spec["key"], spec["name"], spec["title"], spec["etype"], spec["elabel"])
        step.start()
        try:
            if deadline_ok(step):
                spec["fn"](step)
        except SystemExit:
            raise
        except Exception as exc:  # noqa: BLE001
            step.check("unexpected_exception", False, "no exception", f"{type(exc).__name__}: {exc}")
            step.log("unexpected exception:\n" + traceback.format_exc())
            if not step.evidence:
                step.evidence = f"异常中止: {type(exc).__name__}"
        step.finish()
        if not CI and PACE > 0:
            time.sleep(PACE)


run_all()

# ── 汇总 / 报告 ─────────────────────────────────────────────────────────────
DURATION_MS = int((time.monotonic() - START_MONO) * 1000)
PASSED_ASSERT = sum(s["assertions_passed"] for s in STEPS)
TOTAL_ASSERT = sum(s["assertions_total"] for s in STEPS)
PASSED_CASES = sum(s["test_cases_passed"] for s in STEPS)
TOTAL_CASES = sum(s["test_cases_total"] for s in STEPS)
ALL_OK = len(STEPS) == BOUNDARY_TOTAL and all(s["ok"] for s in STEPS) and not FAILURES
if ALL_OK and DURATION_MS > DEADLINE_S * 1000:
    TIMEOUT_FLAG = True
    FAILURES.append({
        "step": 0,
        "step_key": "deadline",
        "step_name": "deadline",
        "assertion": "total_duration_within_deadline",
        "expected": f"<= {DEADLINE_S * 1000} ms",
        "actual": f"{DURATION_MS} ms",
    })
    ALL_OK = False
RESULT = "PASS" if ALL_OK else "FAIL"
EXIT_CODE = 0 if ALL_OK else 1

WORK_KEPT = not (EXPLICIT_OUT and RESULT == "PASS" and not KEEP)

uname = os.uname()
DOC = {
    "schema": SCHEMA,
    "scenario": "membership-boundaries",
    "result": RESULT,
    "exit_code": EXIT_CODE,
    "started_at": STARTED_AT,
    "duration_ms": DURATION_MS,
    "assertions_passed": PASSED_ASSERT,
    "assertions_total": TOTAL_ASSERT,
    "gtest_cases_passed": PASSED_CASES,
    "gtest_cases_total": TOTAL_CASES,
    "timed_out": bool(TIMEOUT_FLAG),
    "failures": FAILURES,
    "steps": STEPS,
    "totals": {
        "boundaries": len(STEPS),
        "boundaries_expected": BOUNDARY_TOTAL,
        "boundaries_passed": sum(1 for s in STEPS if s["ok"]),
        "gtest_cases_passed": PASSED_CASES,
        "gtest_cases_total": TOTAL_CASES,
        "assertions_passed": PASSED_ASSERT,
        "assertions_total": TOTAL_ASSERT,
        "auto_test_boundaries": 3,
        "real_process_boundaries": 1,
    },
    "environment": {
        "build_dir": str(BUILD_DIR),
        "test_bin_dir": str(TEST_BIN_DIR),
        "bin_dir": str(BIN_DIR),
        "platform": {"os": uname.sysname, "kernel": uname.release, "arch": uname.machine},
        "python": sys.version.split()[0],
        "ci": CI,
        "keep": KEEP,
        "deadline_s": DEADLINE_S,
        "timeout_s": STEP_TIMEOUT,
        "pace_s": PACE,
    },
    "artifacts": {
        "dir": str(OUT_DIR),
        "json": "demo.json",
        "summary": "summary.md",
        "logs": "logs",
        "work_dir": str(WORK_DIR),
        "work_dir_kept": WORK_KEPT,
    },
    "limitations": LIMITATIONS,
}


def build_summary_md(doc):
    lines = []
    lines.append("# BusTub 动态成员边界验证演示 · 运行记录")
    lines.append("")
    lines.append(f"- 结果: **{doc['result']}**（exit_code={doc['exit_code']}）")
    lines.append(f"- schema: `{doc['schema']}`")
    lines.append(f"- 开始: {doc['started_at']}")
    lines.append(f"- 总耗时: {doc['duration_ms'] / 1000.0:.2f} s")
    lines.append(f"- 脚本断言: {doc['assertions_passed']}/{doc['assertions_total']} 通过")
    lines.append(f"- gtest 用例: {doc['gtest_cases_passed']}/{doc['gtest_cases_total']} 通过（另有 1 个真实进程负例边界）")
    lines.append(f"- 构建目录: `{doc['environment']['build_dir']}`")
    lines.append(f"- 输出目录: `{doc['artifacts']['dir']}`")
    platform = doc["environment"]["platform"]
    lines.append(
        f"- 平台: {platform['os']} {platform['kernel']} {platform['arch']}；python {doc['environment']['python']}"
    )
    lines.append(f"- 临时工作目录: `{doc['artifacts']['work_dir']}`（{'保留' if doc['artifacts']['work_dir_kept'] else '已清理；日志已复制到输出目录'}）")
    if doc.get("timed_out"):
        lines.append("- 超时: **是**（--deadline 耗尽或单步命令超时）")
    lines.append("")
    lines.append("## 边界与结果")
    lines.append("")
    lines.append("| # | 边界 (name) | 证据类型 | 结果 | 断言 | gtest 用例 | 耗时 | 证据摘要 |")
    lines.append("|---|---|---|---|---|---|---|---|")
    for step in doc["steps"]:
        evidence = (step["evidence"] or "").replace("|", "\\|")
        cases_col = f"{step['test_cases_passed']}/{step['test_cases_total']}" if step["test_cases_total"] else "—（真实进程）"
        lines.append(
            f"| {step['id']} | {step['name']} | {step['evidence_label']} | {'PASS' if step['ok'] else 'FAIL'} "
            f"| {step['assertions_passed']}/{step['assertions_total']} | {cases_col} | {step['duration_ms'] / 1000.0:.2f}s | {evidence} |"
        )
    lines.append("")
    lines.append("## 各边界细节")
    for step in doc["steps"]:
        lines.append("")
        lines.append(f"### {step['id']}. {step['name']} — {'PASS' if step['ok'] else 'FAIL'}")
        lines.append("")
        lines.append(f"- 标题: {step['title']}")
        lines.append(f"- 证据类型: {step['evidence_label']}")
        lines.append(
            f"- 耗时: {step['duration_ms']} ms；断言 {step['assertions_passed']}/{step['assertions_total']}；"
            f"gtest 用例 {step['test_cases_passed']}/{step['test_cases_total']}"
        )
        lines.append(f"- 日志: `{step['log']}`")
        if step.get("extra_logs"):
            lines.append("- 额外日志: " + ", ".join(f"`{p}`" for p in step["extra_logs"]))
        lines.append("- 观察:")
        for key, value in step["observations"].items():
            lines.append(f"  - `{key}`: {value}")
        if step["test_cases"]:
            lines.append("- gtest 用例:")
            for case in step["test_cases"]:
                lines.append(f"  - {'OK' if case['ok'] else 'FAIL'} `{case['name']}` ({case['duration_ms']} ms)")
        lines.append("- 断言:")
        for assertion in step["assertions"]:
            if assertion["ok"]:
                lines.append(f"  - PASS `{assertion['name']}`: {assertion['actual']}")
            else:
                lines.append(
                    f"  - FAIL `{assertion['name']}`: expected `{assertion['expected']}` / actual `{assertion['actual']}`"
                )
    if doc["failures"]:
        lines.append("")
        lines.append("## 失败断言")
        lines.append("")
        lines.append("| STEP | ASSERTION | EXPECTED | ACTUAL |")
        lines.append("|---|---|---|---|")
        for failure in doc["failures"]:
            lines.append(
                f"| {failure['step']} ({failure['step_name']}) | {failure['assertion']} | "
                f"`{failure['expected']}` | `{failure['actual']}` |"
            )
    lines.append("")
    lines.append("## 限制与边界")
    lines.append("")
    for item in doc["limitations"]:
        lines.append(f"- {item}")
    return "\n".join(lines) + "\n"


try:
    dest_logs = OUT_DIR / "logs"
    dest_logs.mkdir(parents=True, exist_ok=True)
    for src in sorted(LOGS_DIR.iterdir()):
        if src.is_file():
            shutil.copyfile(src, dest_logs / src.name)
    (OUT_DIR / "demo.json").write_text(json.dumps(DOC, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    (OUT_DIR / "summary.md").write_text(build_summary_md(DOC), encoding="utf-8")
except OSError as exc:
    print(f"showcase_membership_boundaries: 无法写入输出目录 {OUT_DIR}: {exc}", file=sys.stderr)
    sys.exit(2)

if EXPLICIT_OUT and RESULT == "PASS" and not KEEP:
    shutil.rmtree(WORK_DIR, ignore_errors=True)

if CI:
    print(json.dumps(DOC, ensure_ascii=False))
else:
    emit("")
    emit("=" * 82)
    emit("  BusTub 动态成员边界验证展示（3 个 gtest 自动测试 + 1 个真实进程负例）")
    emit("-" * 82)
    for step in DOC["steps"]:
        cases_col = f"{step['test_cases_passed']}/{step['test_cases_total']}" if step["test_cases_total"] else "—（真实进程）"
        emit(
            f"  {step['id']}. {step['name']:<30} {'PASS' if step['ok'] else 'FAIL'}  "
            f"断言 {step['assertions_passed']}/{step['assertions_total']}  gtest {cases_col}  {step['duration_ms']} ms"
        )
    emit("-" * 82)
    emit(
        f"  RESULT: {DOC['result']}  断言 {DOC['assertions_passed']}/{DOC['assertions_total']}  "
        f"gtest 用例 {DOC['gtest_cases_passed']}/{DOC['gtest_cases_total']}  耗时 {DOC['duration_ms'] / 1000.0:.2f}s"
    )
    emit(f"  输出: {OUT_DIR}（demo.json / summary.md / logs/）")
    emit(f"  临时工作目录: {WORK_DIR}（{'保留' if WORK_KEPT else '已清理；日志已复制到输出目录'}）")
    if DOC["failures"]:
        emit(f"  失败 {len(DOC['failures'])} 项；详情见 demo.json 的 failures 与 summary.md")
    emit("  注意: 步骤 1–3 是 gtest 自动测试（进程内节点），仅步骤 4 是独立进程负例。")
    emit("=" * 82)

sys.exit(EXIT_CODE)
PY
