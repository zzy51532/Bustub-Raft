#!/usr/bin/env bash
# =============================================================================
# scripts/demo/showcase_crash.sh — 崩溃矩阵 / 崩溃注入专项展示（全功能演示补全）
#
# 现有三套演示（showcase_system.sh / sql_raft_checks.sh / showcase_membership.sh）
# 都只覆盖真实进程的 kill/重启，不覆盖 28 个注册崩溃点（P/F/S/I/A）。本脚本把
# 已有构建里的崩溃注入 gtest 二进制编排成一套可重复的演示：
#   1) crash_points_test        28 点崩溃矩阵（P-1..P-6 / F-1..F-6 / S-1..S-5 /
#                               I-1..I-7 / A-1..A-4）+ 登记表自检 + 4 条负向用例
#   2) crash_matrix_smoke_test  崩溃矩阵冒烟 / 注册表一致性 / FaultyFs / 真实崩溃点冒烟
#   3) crash_matrix_test        WAL 层完整崩溃矩阵（fsync 前/后/段边界/正常退出）
#   （可选 --with-membership）  membership_crash_points_test：M-1..M-6 成员崩溃点扩展
#
# 关键口径（诚实登记）：
#   - 28 点 = P/F/S/I/A 五类；测试源码口径为 25 点直接探针真崩 + 3 点等价覆盖
#     （P-4/P-5/F-5 无精确锁内探针，在最近真实指令边界 fork+_exit(9) 真崩并做
#     等价恢复断言，见 docs/整合/34_崩溃矩阵与恢复语义.md §13.2–13.3）。
#   - 本脚本只运行现有二进制，不构建、不改源码；不把未运行或 SKIPPED 的用例称为通过。
#   - 真崩用例是 POSIX-only（fork + execv + _exit(9)）：需 Linux/WSL。
#   - child-only 用例 ChildCrashWorkload 只由父用例经 CrashHarness 以 --gtest_filter
#     拉起；直接跑二进制时按设计 SKIP，不计入断言，也不算失败。
#
# 退出码: 0=PASS | 1=FAIL（用例失败 / 单测 timeout / deadline 耗尽）| 2=预检/参数错误
# 产物: <out>/demo.json（schema=bustub-demo/crash/1）、<out>/summary.md、<out>/logs/
# =============================================================================
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"

SCHEMA="bustub-demo/crash/1"
CI=0
KEEP=0
WITH_MEMBERSHIP=0
PACE="0.2"
DEADLINE_S=300
STEP_TIMEOUT=30
OUT_DIR=""
OUT_DIR_GIVEN=0
WORK_DIR=""
START_MS=0
STARTED_AT=""
TEST_DIR=""
LOGS_DIR=""
MANIFEST=""
SUITES=()

_now_ms() { # 优先用 bash 内建 EPOCHREALTIME（本 WSL 环境里 date 子进程的墙钟偶有回跳）
  if [[ -n "${EPOCHREALTIME:-}" ]]; then
    local t="${EPOCHREALTIME//[.,]/}"
    printf '%s\n' "${t:0:13}"
  else
    date +%s%3N
  fi
}

usage() {
  cat <<'EOF'
用法: bash scripts/demo/showcase_crash.sh [选项]

崩溃矩阵 / 崩溃注入专项展示（不构建、不改源码；只跑现有构建里的 gtest 二进制）：
  1) crash_points_test        28 个注册崩溃点（P/F/S/I/A；25 真崩 + 3 等价覆盖）
                              + 登记表自校验 + 4 条负向用例（全量 34 例 = 33 + 1 child-only SKIP）
  2) crash_matrix_smoke_test  崩溃矩阵冒烟 / 注册表一致性 / FaultyFs / 崩溃点冒烟（8 例 = 7 + 1 child-only SKIP）
  3) crash_matrix_test        WAL 层完整崩溃矩阵（4 例：fsync 前 / fsync 后 / 段边界 / 正常退出）

选项:
  --ci                  人类日志走 stderr；stdout 只输出一行 JSON（schema=bustub-demo/crash/1）
  --out <dir>           输出目录（相对路径按仓库根解析；默认 /var/tmp/bustub-demo-crash.XXXXXX）
                        写入 demo.json / summary.md / logs/<suite>.log 与 .gtest.json
  --deadline <秒>       总时长预算（默认 300）；耗尽后未运行的步骤记为 NOT_RUN（不称为通过），退出码 1
  --timeout <秒>        单个测试二进制的 timeout 上限（默认 30；timeout -k 3 包裹）
  --pace <秒>           非 CI 时每套测试之间的停顿（默认 0.2；--ci 强制 0）
  --keep                成功也保留 /var/tmp 下的测试临时工作目录（失败/超时总是保留）
  --base-port <P>       为兼容 showcase_full.sh 而接受，本脚本不监听端口，忽略该值
  --with-membership     额外运行 membership_crash_points_test（M-1..M-6，独立扩展，不计入 28 点）
  --no-color            接受并忽略（本脚本输出本就不含 ANSI 颜色）
  -h, --help            打印本帮助

退出码: 0=PASS | 1=FAIL（用例失败 / timeout / deadline 耗尽）| 2=预检/参数错误
环境变量: BUILD_DIR（默认 <仓库>/build-linux；测试二进制取 $BUILD_DIR/test/<name>）

断言口径: 本次实际运行的 gtest 可执行用例数（PASS/计入），不含 child-only 分发用例；
          gtest 内部每个 EXPECT_*/ASSERT_* 不单独计数（真实结果见 logs/*.log）。
覆盖口径: 28 点 = crash_points_test 的 P-1..P-6 / F-1..F-6 / S-1..S-5 / I-1..I-7 / A-1..A-4。
          源码口径 25 点直接探针真崩 + 3 点等价覆盖（P-4/P-5/F-5，最近真实边界真崩 + 等价恢复断言）；
          报告分别列出“源码覆盖口径”与“本次实际运行结果”，未运行/SKIPPED 不称为通过。

示例:
  bash scripts/demo/showcase_crash.sh --ci --out /var/tmp/crash-demo --base-port 27300
  bash scripts/demo/showcase_crash.sh --ci --deadline 60 --timeout 20
  bash scripts/demo/showcase_crash.sh --keep --with-membership
EOF
}

_need_arg() { # <option> <value>
  if [[ -z "${2:-}" ]]; then
    echo "showcase_crash: $1 需要一个参数（用 --help 查看用法）" >&2
    exit 2
  fi
}

_norm_uint() { # 非负十进制整数 -> 去前导零；失败返回 1
  local v="${1:-}"
  [[ "$v" =~ ^[0-9]+$ ]] || return 1
  printf '%s\n' "$((10#$v))"
}

parse_args() {
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --ci) CI=1; PACE="0"; shift ;;
      --keep) KEEP=1; shift ;;
      --with-membership) WITH_MEMBERSHIP=1; shift ;;
      --out)
        _need_arg "$1" "${2:-}"
        OUT_DIR="$2"
        OUT_DIR_GIVEN=1
        shift 2
        ;;
      --out=*)
        OUT_DIR="${1#*=}"
        if [[ -z "$OUT_DIR" ]]; then
          echo "showcase_crash: --out 不能为空" >&2
          exit 2
        fi
        OUT_DIR_GIVEN=1
        shift
        ;;
      --deadline)
        _need_arg "$1" "${2:-}"
        DEADLINE_S="$2"
        shift 2
        ;;
      --deadline=*) DEADLINE_S="${1#*=}"; shift ;;
      --timeout)
        _need_arg "$1" "${2:-}"
        STEP_TIMEOUT="$2"
        shift 2
        ;;
      --timeout=*) STEP_TIMEOUT="${1#*=}"; shift ;;
      --pace)
        _need_arg "$1" "${2:-}"
        PACE="$2"
        shift 2
        ;;
      --pace=*) PACE="${1#*=}"; shift ;;
      --base-port)
        # 兼容 showcase_full.sh 的调用约定；本脚本不监听任何端口，值直接忽略。
        _need_arg "$1" "${2:-}"
        shift 2
        ;;
      --base-port=*) shift ;;
      --no-color) shift ;; # 本脚本输出本就无 ANSI 颜色；兼容其它演示脚本的习惯参数
      -h | --help) usage; exit 0 ;;
      *)
        echo "showcase_crash: 未知参数: $1" >&2
        usage >&2
        exit 2
        ;;
    esac
  done

  DEADLINE_S="$(_norm_uint "$DEADLINE_S")" || {
    echo "showcase_crash: --deadline 必须是 >=1 的整数（秒）" >&2
    exit 2
  }
  STEP_TIMEOUT="$(_norm_uint "$STEP_TIMEOUT")" || {
    echo "showcase_crash: --timeout 必须是 >=1 的整数（秒）" >&2
    exit 2
  }
  if (( DEADLINE_S < 1 || STEP_TIMEOUT < 1 )); then
    echo "showcase_crash: --deadline/--timeout 必须 >=1" >&2
    exit 2
  fi
  if [[ ! "$PACE" =~ ^[0-9]+([.][0-9]+)?$ ]]; then
    echo "showcase_crash: --pace 必须是非负数（秒，例如 0 或 0.2）" >&2
    exit 2
  fi

  if [[ "$BUILD_DIR" != /* ]]; then BUILD_DIR="$ROOT/$BUILD_DIR"; fi
  if (( OUT_DIR_GIVEN == 1 )) && [[ "$OUT_DIR" != /* ]]; then
    OUT_DIR="$ROOT/$OUT_DIR"
  fi
  return 0
}

suite_title() {
  case "$1" in
    crash_points_test) echo "28 点崩溃矩阵（P/F/S/I/A）+ 登记表自校验 + 4 条负向用例" ;;
    crash_matrix_smoke_test) echo "崩溃矩阵冒烟 / 注册表一致性 / FaultyFs / 崩溃点冒烟" ;;
    crash_matrix_test) echo "WAL 层完整崩溃矩阵（fsync 前 / fsync 后 / 段边界 / 正常退出）" ;;
    membership_crash_points_test) echo "M 类成员变更崩溃点 M-1..M-6（可选扩展，不计入 28 点）" ;;
    *) echo "$1" ;;
  esac
}

_log() { # CI 时人类日志走 stderr；非 CI 走 stdout
  if (( CI == 1 )); then
    printf '%s\n' "$*" >&2
  else
    printf '%s\n' "$*"
  fi
}

cleanup() {
  local rc=$?
  if [[ -n "${WORK_DIR:-}" && -d "$WORK_DIR" ]]; then
    if (( KEEP == 1 || rc != 0 )); then
      return 0
    fi
    rm -rf -- "$WORK_DIR"
  fi
}

preflight() {
  local problems=() missing_bins=() s
  if [[ "$(uname -s)" != "Linux" ]]; then
    echo "showcase_crash: 预检失败：本脚本面向 Linux/WSL（fork+_exit(9) 真崩用例仅 POSIX；当前平台: $(uname -s)）" >&2
    return 2
  fi
  command -v python3 >/dev/null 2>&1 || problems+=("缺少命令 python3")
  command -v timeout >/dev/null 2>&1 || problems+=("缺少命令 timeout（coreutils）")
  for s in "${SUITES[@]}"; do
    if [[ ! -x "$TEST_DIR/$s" ]]; then
      missing_bins+=("$TEST_DIR/$s")
    fi
  done
  if (( ${#problems[@]} > 0 || ${#missing_bins[@]} > 0 )); then
    echo "showcase_crash: 预检失败：" >&2
    for s in "${problems[@]}"; do echo "  - $s" >&2; done
    for s in "${missing_bins[@]}"; do echo "  - 缺少可执行测试二进制: $s" >&2; done
    if (( ${#missing_bins[@]} > 0 )); then
      echo "" >&2
      echo "本脚本不自动构建；请先用现有工具链构建（BUILD_DIR 可覆盖，当前: $BUILD_DIR）：" >&2
      echo "  cmake -S \"$ROOT\" -B \"$BUILD_DIR\" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo" >&2
      echo "  cmake --build \"$BUILD_DIR\" -j\"\$(nproc)\" --target ${SUITES[*]}" >&2
    fi
    return 2
  fi
  return 0
}

# 运行一个测试二进制：TMPDIR 隔离在 WORK_DIR/tmp/<suite>；输出只进日志文件，
# stdout 污染不了 --ci 的单行 JSON；timeout -k 3 防止 fork 子进程残留。
run_one_suite() { # <index> <total> <suite>
  local idx="$1" total="$2" suite="$3"
  local title elapsed_ms remaining_ms effective_s tmp log gjson
  local t0 t1 rc dur timed_out=0
  title="$(suite_title "$suite")"

  elapsed_ms=$(( $(_now_ms) - START_MS ))
  (( elapsed_ms < 0 )) && elapsed_ms=0
  remaining_ms=$(( DEADLINE_S * 1000 - elapsed_ms ))
  if (( remaining_ms <= 0 )); then
    _log "[$idx/$total] $suite — 因 --deadline ${DEADLINE_S}s 预算耗尽，未运行（不称为通过）"
    printf '%s\t0\t-1\t0\t0\t-\t-\t%s\n' "$suite" "deadline ${DEADLINE_S}s exhausted before start" >> "$MANIFEST"
    return 0
  fi

  effective_s=$(( remaining_ms / 1000 ))
  (( effective_s < 1 )) && effective_s=1
  (( effective_s > STEP_TIMEOUT )) && effective_s=$STEP_TIMEOUT

  tmp="$WORK_DIR/tmp/$suite"
  mkdir -p "$tmp" 2>/dev/null || true
  log="$LOGS_DIR/$suite.log"
  gjson="$LOGS_DIR/$suite.gtest.json"
  rm -f -- "$log" "$gjson"

  _log "[$idx/$total] $suite — $title"
  _log "    运行: TMPDIR=$tmp timeout -k 3 ${effective_s}s $TEST_DIR/$suite --gtest_color=no --gtest_print_time=1 --gtest_output=json:$gjson > $log 2>&1"

  # env -u：不让调用方环境里残留的 BUSTUB_CRASH_* 影响“直接运行”的语义
  # （父用例通过 CrashHarness 给子进程显式注入这些变量；这里清掉再起 gtest）。
  t0=$(_now_ms)
  env -u BUSTUB_CRASH_POINT -u BUSTUB_CRASH_ACTION -u BUSTUB_CRASH_TAG \
    -u BUSTUB_CRASH_POINTS_SCENARIO -u BUSTUB_CRASH_POINTS_WORK_DIR \
    -u BUSTUB_CRASH_SCENARIO -u BUSTUB_CRASH_WORK_DIR \
    -u BUSTUB_MCRASH_SCENARIO -u BUSTUB_MCRASH_DIR \
    TMPDIR="$tmp" TMP="$tmp" TEMP="$tmp" \
    timeout -k 3 "${effective_s}s" \
    "$TEST_DIR/$suite" --gtest_color=no --gtest_print_time=1 --gtest_output="json:$gjson" \
    >"$log" 2>&1
  rc=$?
  t1=$(_now_ms)
  dur=$(( t1 - t0 ))
  (( dur < 0 )) && dur=0
  if (( rc == 124 || rc == 137 )); then timed_out=1; fi

  printf '%s\t1\t%s\t%s\t%s\t%s\t%s\t\n' "$suite" "$rc" "$dur" "$timed_out" "$gjson" "$log" >> "$MANIFEST"
  if (( rc == 0 )); then
    _log "    rc=0 用时 ${dur}ms 日志: $log"
  else
    _log "    rc=$rc 用时 ${dur}ms timed_out=$timed_out 日志: $log"
  fi

  if (( CI == 0 )) && [[ ! "$PACE" =~ ^0+([.]0+)?$ ]]; then
    sleep "$PACE"
  fi
  return 0
}

run_suites() {
  local total="${#SUITES[@]}" idx=0 suite
  for suite in "${SUITES[@]}"; do
    idx=$((idx + 1))
    run_one_suite "$idx" "$total" "$suite"
  done
}

main() {
  parse_args "$@"
  TEST_DIR="$BUILD_DIR/test"
  SUITES=(crash_points_test crash_matrix_smoke_test crash_matrix_test)
  if (( WITH_MEMBERSHIP == 1 )); then
    SUITES+=(membership_crash_points_test)
  fi

  preflight || exit 2

  if (( OUT_DIR_GIVEN == 0 )); then
    OUT_DIR="$(mktemp -d /var/tmp/bustub-demo-crash.XXXXXX 2>/dev/null)" || {
      echo "showcase_crash: 预检失败：无法在 /var/tmp 创建输出目录（可用 --out 指定到可写目录）" >&2
      exit 2
    }
  else
    if ! mkdir -p -- "$OUT_DIR" 2>/dev/null; then
      echo "showcase_crash: 预检失败：无法创建输出目录 $OUT_DIR" >&2
      exit 2
    fi
  fi
  LOGS_DIR="$OUT_DIR/logs"
  if ! mkdir -p -- "$LOGS_DIR" 2>/dev/null; then
    echo "showcase_crash: 预检失败：无法创建日志目录 $LOGS_DIR" >&2
    exit 2
  fi
  # 同一 --out 复用目录时，先移除本脚本自己的旧产物，避免失败/提前退出后残留旧 PASS。
  rm -f -- "$OUT_DIR/demo.json" "$OUT_DIR/summary.md"

  WORK_DIR="$(mktemp -d /var/tmp/bustub-showcase-crash-work.XXXXXX 2>/dev/null || true)"
  if [[ -z "$WORK_DIR" ]]; then
    WORK_DIR="$OUT_DIR/work"
    if ! mkdir -p -- "$WORK_DIR" 2>/dev/null; then
      echo "showcase_crash: 预检失败：无法创建临时工作目录" >&2
      WORK_DIR=""
      exit 2
    fi
  fi
  MANIFEST="$WORK_DIR/manifest.tsv"
  if ! : > "$MANIFEST"; then
    echo "showcase_crash: 预检失败：无法写入临时工作目录 $WORK_DIR" >&2
    exit 2
  fi

  trap cleanup EXIT

  START_MS=$(_now_ms)
  STARTED_AT="$(date +%Y-%m-%dT%H:%M:%S%z)"

  _log "============================================================================"
  _log " BusTub 崩溃矩阵 / 崩溃注入专项展示（showcase_crash.sh）"
  _log " 28 个注册崩溃点（P/F/S/I/A；源码口径 25 真崩 + 3 等价覆盖）+ 冒烟 + WAL 层崩溃矩阵"
  _log "============================================================================"
  _log " 构建目录: $BUILD_DIR"
  _log " 测试目录: $TEST_DIR"
  _log " 输出目录: $OUT_DIR"
  _log " 预算: deadline=${DEADLINE_S}s timeout=${STEP_TIMEOUT}s pace=${PACE}s keep=${KEEP} with_membership=${WITH_MEMBERSHIP}"
  _log ""

  run_suites
  _log "[汇总] 解析 gtest JSON 并写 demo.json / summary.md ..."

  local agg_rc=0
  python3 - "$ROOT" "$OUT_DIR" "$WORK_DIR" "$MANIFEST" "$CI" "$KEEP" "$DEADLINE_S" \
    "$STEP_TIMEOUT" "$PACE" "$START_MS" "$BUILD_DIR" "$WITH_MEMBERSHIP" "$STARTED_AT" <<'PY'
import datetime
import json
import os
import platform
import re
import sys
import time

(
    REPO_ROOT,
    OUT_DIR,
    WORK_DIR,
    MANIFEST,
    CI_S,
    KEEP_S,
    DEADLINE_S,
    TIMEOUT_S,
    PACE_S,
    START_MS_S,
    BUILD_DIR,
    WITH_MEMBERSHIP_S,
    STARTED_AT,
) = sys.argv[1:14]

ci = CI_S == "1"
keep = KEEP_S == "1"
with_membership = WITH_MEMBERSHIP_S == "1"
deadline_s = int(DEADLINE_S)
timeout_s = int(TIMEOUT_S)
pace_s = float(PACE_S)
start_ms = int(START_MS_S)
TEST_DIR = os.path.join(BUILD_DIR, "test")

SCHEMA = "bustub-demo/crash/1"
SUITE_META = {
    "crash_points_test": {
        "title": "28 点崩溃矩阵（P/F/S/I/A）+ 登记表自校验 + 4 条负向用例",
    },
    "crash_matrix_smoke_test": {
        "title": "崩溃矩阵冒烟 / 注册表一致性 / FaultyFs / 崩溃点冒烟",
    },
    "crash_matrix_test": {
        "title": "WAL 层完整崩溃矩阵（fsync 前 / fsync 后 / 段边界 / 正常退出）",
    },
    "membership_crash_points_test": {
        "title": "M 类成员变更崩溃点 M-1..M-6（可选扩展，不计入 28 点）",
    },
}

EXPECTED_POINTS = []
for _cat, _count in (("P", 6), ("F", 6), ("S", 5), ("I", 7), ("A", 4)):
    for _i in range(1, _count + 1):
        EXPECTED_POINTS.append(f"{_cat}-{_i}")
EQUIVALENT_POINTS = {"P-4", "P-5", "F-5"}
EXPECTED_MEMBERSHIP_POINTS = [f"M-{i}" for i in range(1, 7)]
POINT_RE = re.compile(r"^([PFSIA])(\d+)_")
MEMBER_RE = re.compile(r"^M(\d+)_")

failures = []


def add_failure(suite, kind, message, test=None):
    item = {"suite": suite, "kind": kind, "message": str(message)}
    if test is not None:
        item["test"] = test
    failures.append(item)


def secs_to_ms(value):
    if value is None:
        return 0
    text = str(value).strip()
    if not text:
        return 0
    try:
        if text.endswith("ms"):
            return int(round(float(text[:-2])))
        if text.endswith("s"):
            return int(round(float(text[:-1]) * 1000.0))
        return int(round(float(text) * 1000.0))
    except ValueError:
        return 0


def tail_text(path, limit=1200):
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            data = fh.read()
        return data[-limit:]
    except OSError:
        return ""


def rel_to_out(path):
    if not path:
        return "-"
    try:
        rel = os.path.relpath(path, OUT_DIR)
        if not rel.startswith(".."):
            return rel
    except ValueError:
        pass
    return path


def classify(suite, name):
    if name == "ChildCrashWorkload":
        return None, "harness_child_only", None
    if suite == "crash_points_test":
        match = POINT_RE.match(name)
        if match:
            pid = f"{match.group(1)}-{int(match.group(2))}"
            if pid in EXPECTED_POINTS:
                kind = "equivalent_boundary" if pid in EQUIVALENT_POINTS else "real_crash"
                return pid, match.group(1), kind
            return pid, "unexpected", None
        if name == "MatrixCoversAll28PointsWithExplicitStatus":
            return None, "registry_selfcheck", None
        return None, "negative", None
    if suite == "membership_crash_points_test":
        match = MEMBER_RE.match(name)
        if match:
            return f"M-{int(match.group(1))}", "M", None
        if name.startswith("MMatrix"):
            return None, "registry_selfcheck", None
        return None, "membership_other", None
    if suite == "crash_matrix_smoke_test":
        return None, "smoke", None
    if suite == "crash_matrix_test":
        return None, "wal_crash_matrix", None
    return None, "other", None


def status_of_test(raw):
    if raw.get("result") == "SKIPPED":
        return "SKIPPED"
    if raw.get("failures"):
        return "FAIL"
    if raw.get("status") == "RUN" and raw.get("result") == "COMPLETED":
        return "PASS"
    return "NOT_RUN"


# ── 读取 bash 在运行阶段写下的 manifest ──────────────────────────────────────
records = []
with open(MANIFEST, encoding="utf-8") as fh:
    for raw_line in fh:
        line = raw_line.rstrip("\n")
        if not line.strip():
            continue
        parts = line.split("\t")
        if len(parts) < 8:
            parts += [""] * (8 - len(parts))
        name, executed_s, rc_s, elapsed_s, timed_out_s, gjson, log, reason = parts[:8]
        records.append(
            {
                "name": name,
                "executed": executed_s == "1",
                "rc": int(rc_s) if rc_s not in ("", "-") else None,
                "elapsed_ms": int(elapsed_s) if elapsed_s not in ("", "-") else 0,
                "timed_out": timed_out_s == "1",
                "gtest_json": "" if gjson in ("", "-") else gjson,
                "log": "" if log in ("", "-") else log,
                "reason": reason,
            }
        )


def atomic_write(path, text):
    tmp_path = path + ".tmp"
    with open(tmp_path, "w", encoding="utf-8") as fh:
        fh.write(text)
    os.replace(tmp_path, path)


# ── 汇总每一步（按测试二进制分组；组内逐用例）──────────────────────────────────
steps = []
point_results = {}
crash_points_parsed = False

for rec in records:
    name = rec["name"]
    meta = SUITE_META.get(name, {"title": name})
    before_failures = len(failures)
    step = {
        "name": name,
        "title": meta["title"],
        "status": "FAIL",
        "executed": bool(rec["executed"]),
        "rc": rec["rc"],
        "timed_out": bool(rec["timed_out"]),
        "duration_ms": rec["elapsed_ms"],
        "assertions_passed": 0,
        "assertions_total": 0,
        "child_only_skips": 0,
        "log": rec["log"],
        "gtest_json": rec["gtest_json"],
        "tests": [],
        "error": None,
    }
    if not rec["executed"]:
        step["status"] = "NOT_RUN"
        step["error"] = rec["reason"] or "未运行（deadline 预算耗尽）"
        add_failure(name, "not_run", step["error"])
        steps.append(step)
        continue

    doc = None
    if rec["gtest_json"] and os.path.exists(rec["gtest_json"]):
        try:
            with open(rec["gtest_json"], encoding="utf-8") as fh:
                doc = json.load(fh)
        except (OSError, ValueError) as exc:
            step["error"] = f"gtest JSON 无法解析: {exc}"
    else:
        step["error"] = "gtest JSON 未生成"

    if doc is None:
        step["status"] = "FAIL"
        kind = "timeout" if rec["timed_out"] else "missing_gtest_json"
        msg = f"{step['error']}（rc={rec['rc']}，timed_out={rec['timed_out']}，用时 {rec['elapsed_ms']}ms）"
        tail = tail_text(rec["log"])
        if tail.strip():
            msg += "；日志尾部: " + tail.strip()[-600:]
        add_failure(name, kind, msg)
        steps.append(step)
        continue

    raw_tests = []
    for block in doc.get("testsuites", []) or []:
        raw_tests.extend(block.get("testsuite", []) or [])

    for raw in raw_tests:
        tname = raw.get("name", "")
        st = status_of_test(raw)
        point, category, coverage_kind = classify(name, tname)
        fail_msgs = [
            f.get("failure", "")
            for f in (raw.get("failures") or [])
            if isinstance(f, dict)
        ]
        fail_text = "\n".join(m for m in fail_msgs if m).strip() or None
        item = {
            "name": tname,
            "point": point,
            "category": category,
            "coverage_kind": coverage_kind,
            "status": st,
            "counted": tname != "ChildCrashWorkload",
            "duration_ms": secs_to_ms(raw.get("time")),
            "failure": fail_text,
        }
        if tname == "ChildCrashWorkload":
            if st == "SKIPPED":
                step["child_only_skips"] += 1
            else:
                add_failure(
                    name,
                    "harness_child_unexpected",
                    f"ChildCrashWorkload 直接运行结果为 {st}（按设计直接运行时应为 SKIPPED）",
                    test=tname,
                )
        else:
            step["assertions_total"] += 1
            if st == "PASS":
                step["assertions_passed"] += 1
            elif st == "SKIPPED":
                add_failure(
                    name,
                    "unexpected_skip",
                    "用例被 SKIP（不是通过；Linux 上除 child-only 分发用例外不应出现 SKIP）",
                    test=tname,
                )
            elif st == "FAIL":
                add_failure(
                    name,
                    "test_failed",
                    fail_text or f"gtest 用例失败（rc={rec['rc']}，日志: {rec['log']}）",
                    test=tname,
                )
            else:
                add_failure(
                    name,
                    "test_not_run",
                    f"用例状态 {raw.get('status')}/{raw.get('result')}（未完成，不称为通过）",
                    test=tname,
                )
            if category == "unexpected":
                add_failure(
                    name,
                    "unexpected_point",
                    f"出现 28 点表之外的崩溃点用例: {tname}",
                    test=tname,
                )
        step["tests"].append(item)

    step["gtest_summary"] = {
        "tests": doc.get("tests"),
        "failures": doc.get("failures"),
        "time": doc.get("time"),
    }

    if len(step["tests"]) == 0:
        step["error"] = step["error"] or "gtest JSON 中没有任何用例"
        add_failure(name, "no_tests", step["error"])
    if rec["timed_out"]:
        add_failure(
            name,
            "timeout",
            f"timeout 包裹触发（rc={rec['rc']}，用时 {rec['elapsed_ms']}ms，日志: {rec['log']}）",
        )
    elif rec["rc"] != 0 and len(failures) == before_failures:
        add_failure(name, "suite_exit", f"gtest 进程 rc={rec['rc']}（日志: {rec['log']}）")

    had_failure = len(failures) > before_failures
    step_ok = (
        rec["rc"] == 0
        and not rec["timed_out"]
        and not had_failure
        and step["assertions_total"] > 0
        and step["assertions_passed"] == step["assertions_total"]
    )
    step["status"] = "PASS" if step_ok else "FAIL"
    steps.append(step)

    if name == "crash_points_test":
        crash_points_parsed = True
        for item in step["tests"]:
            pid = item["point"]
            if not pid or item["category"] == "unexpected":
                continue
            if pid in point_results:
                add_failure(
                    "crash_points_test",
                    "duplicate_point",
                    f"崩溃点 {pid} 出现多个用例（已忽略后出现的 {item['name']}）",
                    test=item["name"],
                )
            else:
                point_results[pid] = item

# ── 28 点矩阵：源码口径 vs 本次实际运行 ───────────────────────────────────────
points_list = []
for pid in EXPECTED_POINTS:
    found = point_results.get(pid)
    points_list.append(
        {
            "id": pid,
            "category": pid.split("-")[0],
            "test": found["name"] if found else None,
            "coverage_kind": "equivalent_boundary" if pid in EQUIVALENT_POINTS else "real_crash",
            "status": found["status"] if found else "NOT_RUN",
            "duration_ms": found["duration_ms"] if found else 0,
        }
    )

points_executed = sum(1 for p in points_list if p["status"] in ("PASS", "FAIL"))
points_passed = sum(1 for p in points_list if p["status"] == "PASS")
points_failed = sum(1 for p in points_list if p["status"] == "FAIL")
points_skipped = sum(1 for p in points_list if p["status"] == "SKIPPED")
points_not_run = sum(1 for p in points_list if p["status"] == "NOT_RUN")

registry_test_name = "MatrixCoversAll28PointsWithExplicitStatus"
registry_status = "NOT_RUN"
cp_step = next((s for s in steps if s["name"] == "crash_points_test"), None)
if cp_step is not None:
    for item in cp_step["tests"]:
        if item["name"] == registry_test_name:
            registry_status = item["status"]
            break

if crash_points_parsed:
    for p in points_list:
        if p["status"] != "PASS":
            add_failure(
                "crash_points_test",
                "crash_point_not_passed",
                f"崩溃点 {p['id']} 本次结果={p['status']}（未通过的点不计入覆盖，不称为通过）",
                test=p["test"],
            )
    if registry_status != "PASS":
        add_failure(
            "crash_points_test",
            "registry_selfcheck_not_passed",
            f"28 点登记表自校验用例结果={registry_status}",
            test=registry_test_name,
        )

points_28 = {
    "expected": len(EXPECTED_POINTS),
    "executed": points_executed,
    "passed": points_passed,
    "failed": points_failed,
    "skipped": points_skipped,
    "not_run": points_not_run,
    "all_passed_this_run": points_passed == len(EXPECTED_POINTS) and points_executed == len(EXPECTED_POINTS),
    "registry_selfcheck_test": registry_test_name,
    "registry_selfcheck": registry_status,
    "source_coverage": {
        "real_crash_at_point_boundary": 25,
        "equivalent_coverage": 3,
        "equivalent_points": ["P-4", "P-5", "F-5"],
        "note": (
            "源码口径（静态事实，非本轮重新审计）：test/recovery/crash_points_test.cpp 的 kPointStatus 与 "
            "docs/整合/34_崩溃矩阵与恢复语义.md §13.2–13.3 登记 25 点直接探针真崩（fork+_exit(9)）"
            "+ 3 点等价覆盖（P-4/P-5/F-5 无精确锁内探针，在最近真实指令边界真崩并做等价恢复断言）。"
            "本次实际是否运行/通过见上表 status 与 passed/executed 字段。"
        ),
    },
    "points": points_list,
}

if not any(s["name"] == "crash_points_test" for s in steps):
    add_failure("crash_points_test", "suite_missing", "没有任何 crash_points_test 步骤")

# ── 可选：M 类成员崩溃点（独立扩展，不计入 28 点）──────────────────────────────
if not with_membership:
    membership_points = {
        "requested": False,
        "executed_in_this_run": False,
        "note": "M-1..M-6 为独立扩展，本次未运行（启用 --with-membership 可额外运行），不属于 28 点统计",
    }
else:
    m_results = {}
    membership_step = next((s for s in steps if s["name"] == "membership_crash_points_test"), None)
    membership_parsed = membership_step is not None and membership_step["executed"] and bool(membership_step["tests"])
    if membership_parsed:
        for item in membership_step["tests"]:
            pid = item["point"]
            if pid and pid in EXPECTED_MEMBERSHIP_POINTS and pid not in m_results:
                m_results[pid] = item
        m_points = []
        for pid in EXPECTED_MEMBERSHIP_POINTS:
            found = m_results.get(pid)
            m_points.append(
                {
                    "id": pid,
                    "test": found["name"] if found else None,
                    "status": found["status"] if found else "NOT_RUN",
                    "duration_ms": found["duration_ms"] if found else 0,
                }
            )
        for mp in m_points:
            if mp["status"] != "PASS":
                add_failure(
                    "membership_crash_points_test",
                    "membership_point_not_passed",
                    f"成员崩溃点 {mp['id']} 本次结果={mp['status']}（未通过不计入覆盖）",
                    test=mp["test"],
                )
        m_passed = sum(1 for mp in m_points if mp["status"] == "PASS")
        m_executed = sum(1 for mp in m_points if mp["status"] in ("PASS", "FAIL"))
        membership_points = {
            "requested": True,
            "executed_in_this_run": True,
            "expected": 6,
            "executed": m_executed,
            "passed": m_passed,
            "all_passed_this_run": m_passed == 6,
            "note": "M-1..M-6 为独立扩展，不计入 28 点；仅在 --with-membership 时运行",
            "points": m_points,
        }
    else:
        membership_points = {
            "requested": True,
            "executed_in_this_run": False,
            "expected": 6,
            "executed": 0,
            "passed": 0,
            "all_passed_this_run": False,
            "note": "已启用 --with-membership，但 membership_crash_points_test 未产生可解析的 gtest 结果",
        }
        if membership_step is None:
            add_failure("membership_crash_points_test", "suite_missing", "已请求 --with-membership 但没有对应测试步骤")

if not steps:
    add_failure("showcase_crash", "no_steps", "没有任何测试步骤被执行")

# ── 汇总结果与 JSON ──────────────────────────────────────────────────────────
assertions_passed = sum(s["assertions_passed"] for s in steps)
assertions_total = sum(s["assertions_total"] for s in steps)
duration_ms = max(0, int(round(time.time() * 1000.0 - start_ms)))
finished_at = datetime.datetime.now().astimezone().isoformat(timespec="seconds")

steps_ok = bool(steps) and all(s["status"] == "PASS" and s["executed"] for s in steps)
points_ok = (
    points_28["passed"] == len(EXPECTED_POINTS)
    and points_28["executed"] == len(EXPECTED_POINTS)
    and points_28["registry_selfcheck"] == "PASS"
)
membership_ok = True
if with_membership:
    membership_ok = bool(membership_points.get("all_passed_this_run"))
    if not membership_points.get("executed_in_this_run"):
        membership_ok = False

ok = steps_ok and points_ok and membership_ok and not failures
if not ok and not failures:
    add_failure("showcase_crash", "unspecified", "汇总判定非 PASS，但未记录具体失败项")

doc = {
    "schema": SCHEMA,
    "result": "PASS" if ok else "FAIL",
    "assertions_passed": assertions_passed,
    "assertions_total": assertions_total,
    "duration_ms": duration_ms,
    "steps": steps,
    "failures": failures,
    "points_28": points_28,
    "membership_points": membership_points,
    "config": {
        "deadline_s": deadline_s,
        "timeout_s": timeout_s,
        "pace_s": pace_s,
        "ci": ci,
        "keep": keep,
        "with_membership": with_membership,
    },
    "environment": {
        "platform": platform.platform(),
        "python": platform.python_version(),
        "repo_root": REPO_ROOT,
        "build_dir": BUILD_DIR,
        "test_dir": TEST_DIR,
        "out_dir": OUT_DIR,
        "work_dir": WORK_DIR,
        "workdir_kept": bool(keep or not ok),
        "tmpdir_isolated": True,
    },
    "summary_path": os.path.join(OUT_DIR, "summary.md"),
    "started_at": STARTED_AT,
    "finished_at": finished_at,
}


def truncate(text, limit=500):
    text = str(text).replace("\n", " ")
    return text if len(text) <= limit else text[:limit] + "…"


def render_md(doc):
    L = []
    A = L.append
    env = doc["environment"]
    cfg = doc["config"]
    P = doc["points_28"]
    A("# 崩溃矩阵 / 崩溃注入专项展示（showcase_crash.sh）")
    A("")
    A(f"- 结果: **{doc['result']}**")
    A(
        "- 断言（本次实际运行的 gtest 用例数，不含 child-only 分发用例）: "
        f"**{doc['assertions_passed']}/{doc['assertions_total']}**"
    )
    A(f"- 总耗时: {doc['duration_ms'] / 1000.0:.2f} s")
    A(f"- 构建目录: `{env['build_dir']}`")
    A(f"- 输出目录: `{env['out_dir']}`")
    A(
        f"- 临时工作目录: `{env['work_dir']}`"
        f"（{'已保留' if env['workdir_kept'] else '成功后已清理；--keep 可保留'}）"
    )
    A(
        f"- 参数: `--deadline {cfg['deadline_s']} --timeout {cfg['timeout_s']} --pace {cfg['pace_s']}`；"
        f"`--keep={int(cfg['keep'])}`，`--with-membership={int(cfg['with_membership'])}`"
    )
    ran = [s["name"] for s in doc["steps"] if s["executed"]]
    not_ran = [s["name"] for s in doc["steps"] if not s["executed"]]
    A(f"- 本次实际运行: {', '.join('`' + n + '`' for n in ran) if ran else '（无）'}")
    if not_ran:
        A(f"- 本次未运行: {', '.join('`' + n + '`' for n in not_ran)}（**不称为通过**）")
    A("")
    A("## 1. 本次实际跑了什么")
    A("")
    A("| # | 测试二进制 | 内容 | 结果 | 用例 PASS/计入 | child-only SKIP | 耗时(ms) |")
    A("|---|---|---|---|---|---|---|")
    for i, s in enumerate(doc["steps"], 1):
        status = s["status"] + ("" if s["executed"] else "（未运行）")
        A(
            f"| {i} | `{s['name']}` | {s['title']} | **{status}** | "
            f"{s['assertions_passed']}/{s['assertions_total']} | {s['child_only_skips']} | {s['duration_ms']} |"
        )
    A(
        f"| | **合计** | | **{doc['result']}** | **{doc['assertions_passed']}/{doc['assertions_total']}** | "
        f"{sum(s['child_only_skips'] for s in doc['steps'])} | {doc['duration_ms']} |"
    )
    A("")
    A(
        "说明：本脚本只运行现有构建出的 gtest 二进制，不重新编译、不改测试源码；每个 gtest 可执行用例计为 1 条断言，"
        "`ChildCrashWorkload` 是父用例经 CrashHarness 以 `--gtest_filter` 拉起的 child-only 分发用例，"
        "直接运行二进制时按设计 SKIP，不计入断言、也不算失败。"
    )
    A("")
    A("## 2. 28 个注册崩溃点（P/F/S/I/A）")
    A("")
    A(
        f"- 本次实际执行并通过: **{P['passed']}/28**（出现在本轮 gtest 结果中: {P['executed']}/28；"
        f"FAIL: {P['failed']}；SKIPPED: {P['skipped']}；未出现: {P['not_run']}）"
    )
    A(f"- 登记表自校验用例 `{P['registry_selfcheck_test']}` 本次结果: **{P['registry_selfcheck']}**")
    A(
        "- 源码覆盖口径（静态事实，见 `test/recovery/crash_points_test.cpp` 的 `kPointStatus` 与 "
        "`docs/整合/34_崩溃矩阵与恢复语义.md` §13.2–13.3）: "
        f"**{P['source_coverage']['real_crash_at_point_boundary']} 点真崩**"
        "（在崩溃点边界 `fork`+`_exit(9)` + 父进程同目录恢复断言）+ "
        f"**{P['source_coverage']['equivalent_coverage']} 点等价覆盖**"
        f"（{', '.join(P['source_coverage']['equivalent_points'])}，无精确锁内探针，"
        "在最近真实指令边界真崩并做等价恢复断言）。"
    )
    A("- 下表“本次结果”只代表本次脚本实际运行的结果；`NOT_RUN`/`SKIPPED` 都**不称为通过**。")
    A("")
    A("| 崩溃点 | 区 | 测试用例 | 源码覆盖口径 | 本次结果 | 耗时(ms) |")
    A("|---|---|---|---|---|---|")
    for p in P["points"]:
        if p["coverage_kind"] == "equivalent_boundary":
            kind = "等价覆盖（最近边界真崩）"
        elif p["coverage_kind"] == "real_crash":
            kind = "真崩（点边界）"
        else:
            kind = "—"
        tname = f"`{p['test']}`" if p["test"] else "—"
        A(f"| {p['id']} | {p['category']} | {tname} | {kind} | **{p['status']}** | {p['duration_ms']} |")
    A("")
    A(
        f"**小结**：本次 28 点用例 {P['passed']}/28 PASS；源码口径 25 真崩 + 3 等价覆盖。"
        "两者口径分离，避免把“源码里登记了”当成“本次跑了并通过”。"
    )
    A("")
    A("## 3. 各测试二进制用例明细")
    A("")
    for s in doc["steps"]:
        A(f"### `{s['name']}` — {s['status']}")
        A("")
        if not s["executed"]:
            A(f"- 未运行：{s.get('error') or '—'}")
            A("")
            continue
        A(
            f"- rc={s['rc']}，timed_out={s['timed_out']}，耗时 {s['duration_ms']} ms，"
            f"断言 {s['assertions_passed']}/{s['assertions_total']}，child-only SKIP {s['child_only_skips']}"
        )
        A(f"- 日志: `{rel_to_out(s['log'])}`；gtest JSON: `{rel_to_out(s['gtest_json'])}`")
        if s.get("error"):
            A(f"- 错误: {truncate(s['error'])}")
        A("")
        if s["tests"]:
            A("| 用例 | 崩溃点 | 分类 | 结果 | 计入断言 | 耗时(ms) |")
            A("|---|---|---|---|---|---|")
            for t in s["tests"]:
                pt = t["point"] or "—"
                counted = "是" if t["counted"] else "否（child-only）"
                A(
                    f"| `{t['name']}` | {pt} | {t['category']} | **{t['status']}** | {counted} | {t['duration_ms']} |"
                )
            A("")
        failed_tests = [t for t in s["tests"] if t.get("failure")]
        if failed_tests:
            A("失败详情：")
            A("")
            for t in failed_tests:
                A(f"- `{t['name']}`:")
                A("")
                A("```")
                A(t["failure"])
                A("```")
                A("")
    A("## 4. M 类成员崩溃点（独立扩展，不计入 28 点）")
    A("")
    M = doc["membership_points"]
    if not M.get("requested"):
        A(f"- {M['note']}")
    elif not M.get("executed_in_this_run"):
        A(f"- {M['note']}")
    else:
        A(f"- 本次实际执行并通过: **{M['passed']}/6**（{M['note']}）")
        A("")
        A("| 崩溃点 | 测试用例 | 本次结果 | 耗时(ms) |")
        A("|---|---|---|---|")
        for mp in M["points"]:
            tname = f"`{mp['test']}`" if mp["test"] else "—"
            A(f"| {mp['id']} | {tname} | **{mp['status']}** | {mp['duration_ms']} |")
    A("")
    A("## 5. 失败")
    A("")
    if doc["failures"]:
        for f in doc["failures"]:
            t = f" / `{f['test']}`" if f.get("test") else ""
            A(f"- [{f['suite']}{t}] **{f['kind']}**: {truncate(f['message'])}")
    else:
        A("- 无")
    A("")
    A("## 6. 口径与限制")
    A("")
    A("- 本脚本**不构建、不改源码、不注入新的崩溃**；它只编排并解析现有 `build-linux/test`（或 `BUILD_DIR`）里的 gtest 二进制。")
    A(
        "- 28 点 = `crash_points_test` 的 P-1..P-6 / F-1..F-6 / S-1..S-5 / I-1..I-7 / A-1..A-4"
        "（`AllCrashPoints()`）；M-1..M-6 仅在 `--with-membership` 时额外运行，单独统计、不计入 28 点。"
    )
    A(
        "- 默认运行 3 个二进制：`crash_points_test`（全量 34 例：28 点 + 登记自检 + 4 负向 + 1 child-only）、"
        "`crash_matrix_smoke_test`（8 例：7 + 1 child-only）、`crash_matrix_test`（WAL 层 4 例）。"
        "未运行的用例不会被计为通过。"
    )
    A("- 真崩用例是 POSIX-only（`fork` + `execv` + `_exit(9)`）；本脚本预检要求 Linux/WSL。Windows 上这些用例会 SKIP，不能算通过。")
    A(
        "- 测试临时数据通过 `TMPDIR` 隔离在 `/var/tmp/...` 工作目录（或 `--out` 下的兜底目录）；"
        "成功且未 `--keep` 时清理，失败/超时/`--keep` 时保留工作目录便于排查。"
    )
    A("- 断言总数 = 实际运行的非 child-only gtest 用例数；不代表 gtest 内部每个 `EXPECT_*` / `ASSERT_*` 的计数。")
    A("- `--deadline` 预算耗尽或单测 `timeout` 触发都判 FAIL（退出码 1）；未运行的步骤在 JSON 中标记为 `NOT_RUN` 并写入 `failures`。")
    A("- 结果只证明本机本次运行；日志见 `logs/` 下逐二进制的 `.log` 与 `.gtest.json`。")
    return "\n".join(L) + "\n"


def render_text(doc):
    L = []
    A = L.append
    line = "=" * 76
    A(line)
    A(f" BusTub 崩溃矩阵 / 崩溃注入专项展示 — {doc['result']}")
    A(line)
    A(f"断言（实际运行的 gtest 用例）: {doc['assertions_passed']}/{doc['assertions_total']}")
    A(f"总耗时: {doc['duration_ms'] / 1000.0:.2f} s")
    A("本次实际运行: " + (", ".join(s["name"] for s in doc["steps"] if s["executed"]) or "（无）"))
    P = doc["points_28"]
    A(
        f"28 个注册崩溃点: 本次 {P['passed']}/28 PASS（登记表自校验: {P['registry_selfcheck']}；"
        "源码口径 25 真崩 + 3 等价覆盖 P-4/P-5/F-5）"
    )
    M = doc["membership_points"]
    if M.get("requested"):
        A(f"M 类成员崩溃点（独立扩展，不计入 28 点）: 本次 {M.get('passed', 0)}/6 PASS")
    else:
        A("M 类成员崩溃点（独立扩展，不计入 28 点）: 本次未运行（--with-membership 可选）")
    A("")
    for idx, s in enumerate(doc["steps"], 1):
        A(f"[{idx}/{len(doc['steps'])}] {s['name']} — {s['status']}" + ("" if s["executed"] else "（未运行）"))
        A(f"    {s['title']}")
        if not s["executed"]:
            A(f"    未运行原因: {s.get('error') or '—'}")
            A("")
            continue
        A(
            f"    rc={s['rc']} 用时={s['duration_ms']}ms 断言={s['assertions_passed']}/{s['assertions_total']} "
            f"child-only-SKIP={s['child_only_skips']}"
        )
        A(f"    日志: {s['log']}")
        for t in s["tests"]:
            pt = t["point"] if t["point"] else ""
            kind = ""
            if t.get("coverage_kind") == "equivalent_boundary":
                kind = "equiv-boundary"
            elif t.get("coverage_kind") == "real_crash":
                kind = "real-crash"
            suffix = ""
            if t["status"] == "SKIPPED" and not t["counted"]:
                suffix = "  (child-only，按设计 SKIP，不计入断言)"
            A(
                f"    {pt:<5} {t['status']:<7} {t['duration_ms']:>5}ms  {kind:<14} "
                f"{t['name']}{suffix}"
            )
        A("")
    if doc["failures"]:
        A(f"失败 ({len(doc['failures'])}):")
        for f in doc["failures"]:
            A(f"  - [{f['suite']}] {f['kind']}: {truncate(f['message'], 300)}")
    else:
        A("失败: 无")
    A("")
    A(f"输出: {os.path.join(OUT_DIR, 'demo.json')}")
    A(f"      {os.path.join(OUT_DIR, 'summary.md')}")
    env = doc["environment"]
    if env["workdir_kept"]:
        A(f"工作目录已保留: {env['work_dir']}")
    else:
        A("工作目录已清理（--keep 可保留）")
    return "\n".join(L)


atomic_write(os.path.join(OUT_DIR, "summary.md"), render_md(doc))
atomic_write(os.path.join(OUT_DIR, "demo.json"), json.dumps(doc, ensure_ascii=False, indent=2) + "\n")
if ci:
    sys.stdout.write(json.dumps(doc, ensure_ascii=False, separators=(",", ":")) + "\n")
else:
    sys.stdout.write(render_text(doc) + "\n")
sys.stdout.flush()
sys.exit(0 if ok else 1)
PY
  agg_rc=$?

  if (( agg_rc != 0 && agg_rc != 1 )) || [[ ! -s "$OUT_DIR/demo.json" ]]; then
    echo "showcase_crash: 汇总阶段异常（python rc=$agg_rc）；见上方 stderr" >&2
    local dur fallback_json
    dur=$(( $(_now_ms) - START_MS ))
    fallback_json="$(printf '{"schema":"%s","result":"FAIL","assertions_passed":0,"assertions_total":0,"duration_ms":%s,"steps":[],"failures":[{"suite":"showcase_crash","kind":"aggregator_error","message":"aggregation failed; see stderr"}]}' "$SCHEMA" "$dur")"
    printf '%s\n' "$fallback_json" > "$OUT_DIR/demo.json" 2>/dev/null || true
    printf '# 崩溃矩阵 / 崩溃注入专项展示\n\n- 结果: **FAIL**（汇总阶段异常，详见 stderr 与日志）\n' > "$OUT_DIR/summary.md" 2>/dev/null || true
    if (( CI == 1 )); then
      printf '%s\n' "$fallback_json"
    fi
    exit 1
  fi
  exit "$agg_rc"
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
  main "$@"
fi
