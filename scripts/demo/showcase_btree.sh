#!/usr/bin/env bash
# =============================================================================
# scripts/demo/showcase_btree.sh — B+ 树并发专项展示（in-process gtest + 基准）
#
# 这不是复制层真实进程 e2e。脚本只做两件事：
#   1) 运行 3 个现有并发 gtest 二进制（12 个用例，具体数量以 --gtest_list_tests 为准）：
#        b_plus_tree_concurrency_model_test   4 个用例
#        b_plus_tree_structural_conflict_test >=4 个用例
#        b_plus_tree_iterator_concurrent_test 4 个用例
#      显式设置 BUSTUB_BTREE_CONCURRENCY_MODE=crabbing；默认 BTREE_TEST_PROFILE=smoke
#      （ScaleTestOps 减半、用例不减；可 export BTREE_TEST_PROFILE=ci 放大）。
#   2) 现场运行 bustub-btree-bench 两次（write-heavy uniform, 8 threads, 100k keys,
#      warmup 300ms + measure 1500ms, repeats=1, seed=424242, tombstones=0）：
#        global   （旧整树 shared_mutex 基线）
#        crabbing （读写 latch crabbing）
#      断言 verify/passed 与零错误，并断言 crabbing 写吞吐或写 p99 至少一项改善 >= 1.25x。
#      每次先删除目标 JSON，结果只来自本次真实运行，不读取旧 artifact。
#
# 退出码: 0=PASS | 1=测试/基准/收益断言失败或超时 | 2=参数/预检错误
# 输出: --out <dir>/demo.json 与 summary.md；原始证据在 <out>/raw/。
#
# 环境变量:
#   BUILD_DIR          默认 <repo>/build-linux；测试二进制取 $BUILD_DIR/test
#   BTREE_BENCH_BIN    可选：显式指定兼容的基准二进制（需支持 --concurrency-mode/--json）
#   BTREE_TEST_PROFILE 默认 smoke（原样传给 gtest；ci / nightly 可放大操作数）
# 基准二进制查找顺序：BTREE_BENCH_BIN -> $BUILD_DIR/bin/bustub-btree-bench ->
#   <repo>/build-btree-tests/bin -> <repo>/build/bin -> <repo>/build*/bin。
#   只接受 --help 中含 --concurrency-mode 与 --json 的版本；旧版仅支持 --duration
#   会被跳过。若选中的不是 $BUILD_DIR 下的二进制，报告里 bench_fallback=true 并写明原因。
# =============================================================================
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

SCHEMA="bustub-demo/btree/1"
CI=0
KEEP=0
PACE_MS=200
DEADLINE_MS=120000
STEP_TIMEOUT_MS=45000
OUT_DIR=""
BUILD_DIR_INPUT="${BUILD_DIR:-}"
BUILD_DIR=""
BENCH_BIN=""
BENCH_NOTE=""
BENCH_FALLBACK=0
BENCH_HELP_OK=0
PROFILE="${BTREE_TEST_PROFILE:-smoke}"
RAW_DIR=""
PLAN_TSV=""
META_TSV=""
START_MS=0
NEXT_STEP_ID=1
PRECHECK_ERROR=""
OUTPUT_READY=0
CI_HINT=0
HELP_REQUESTED=0
OUT_HINT=""
TEST_MODEL_BIN=""
TEST_STRUCTURAL_BIN=""
TEST_ITERATOR_BIN=""

# 基准参数固定，便于断言两侧 config 完全一致；全部作为 CLI 显式传给 benchmark。
BENCH_DURATION_MS=1500
BENCH_WARMUP_MS=300
BENCH_REPEATS=1
BENCH_KEYS=100000
BENCH_BPM_SIZE=1024
BENCH_SEED=424242
BENCH_THREADS=8
BENCH_WORKLOAD="write-heavy"
BENCH_DISTRIBUTION="uniform"
BENCH_TOMBSTONES=0
BENCH_READ_RATIO=20
BENCH_WRITE_RATIO=80
BENCH_SCAN_LENGTH=256

_now_ms() { date +%s%3N; }

_out() { # 人类可读输出：CI 模式走 stderr（stdout 只留给最后一行 JSON）
  if [[ "$CI" -eq 1 ]]; then
    printf '%s\n' "$*" >&2
  else
    printf '%s\n' "$*"
  fi
}

usage() {
  cat <<'EOF'
用法: bash scripts/demo/showcase_btree.sh [选项]

B+ 树并发专项展示（in-process gtest + 进程内基准；不是复制层真实进程 e2e）：
  1) 运行 3 个并发 gtest 二进制（12 个用例；默认 BTREE_TEST_PROFILE=smoke）
     concurrency_model / structural_conflict / iterator_concurrent，统一
     BUSTUB_BTREE_CONCURRENCY_MODE=crabbing。
  2) 现场运行 bustub-btree-bench 的 global 与 crabbing 各一次：
     write-heavy uniform, 8 threads, 100k keys, warmup 300ms + measure 1500ms,
     repeats=1, seed=424242, tombstones=0；比较写吞吐与写 p99
     （验收：至少一项改善 >= 1.25x，且两侧 verify/passed 正常、零错误）。

选项:
  --ci                无颜色；stdout 只输出一行 JSON（schema=bustub-demo/btree/1），
                      人类日志走 stderr；写 <out>/demo.json 与 <out>/summary.md
  --out <dir>         输出目录（相对路径按仓库根解析；默认 /var/tmp/bustub-demo-btree-<时间戳>-<pid>）
  --deadline <秒>     总时长上限（默认 120；耗尽后未跑步骤记失败，最终 FAIL 退出 1）
  --timeout <秒>      单步超时（每个 gtest 二进制 / 每次 benchmark；默认 45）
  --pace <秒>         步骤间停顿（默认 0.2；--ci 强制 0）
  --keep              成功也保留原始输出（兼容参数；本脚本默认即把原始证据留在 <out>/raw）
  --base-port <P>     接受并忽略（showcase_full 兼容参数）
  -h, --help          打印本帮助

退出码: 0=PASS | 1=FAIL（断言失败或超时）| 2=参数/预检错误

环境变量:
  BUILD_DIR           默认 <仓库>/build-linux；测试二进制从 $BUILD_DIR/test 取。
                      基准二进制优先取 $BUILD_DIR/bin/bustub-btree-bench，若缺失或
                      为旧版（仅支持 --duration）会自动选用其他已构建目录的兼容版本，
                      并在报告 bench_fallback=true / bench_note 中注明。
  BTREE_BENCH_BIN     显式指定兼容基准二进制（可选）。
  BTREE_TEST_PROFILE  默认 smoke；传给 gtest 的 BTREE_TEST_PROFILE（smoke 将操作数减半，
                      不减少用例；ci/nightly 可放大）。

产物:
  <out>/demo.json     schema=bustub-demo/btree/1，含 steps/assertions/failures/benchmark
  <out>/summary.md    范围声明、步骤表、gtest 用例、基准对比、断言明细、边界
  <out>/raw/          本次运行现场：plan.tsv / meta.tsv / list_*.txt / test_*.log / bench_*.json / bench_*.log

示例:
  bash scripts/demo/showcase_btree.sh
  bash scripts/demo/showcase_btree.sh --ci --out /var/tmp/btree_demo
  BUILD_DIR=build-btree-tests bash scripts/demo/showcase_btree.sh --ci --deadline 180 --timeout 60
  BTREE_TEST_PROFILE=ci bash scripts/demo/showcase_btree.sh --out /var/tmp/btree_full_profile
EOF
}

_meta_safe() {
  printf '%s' "${1:-}" | tr '\n\r\t' '   '
}

resolve_out_dir() {
  local d="${1:-}"
  if [[ -z "$d" ]]; then
    OUT_DIR="/var/tmp/bustub-demo-btree-$(date +%Y%m%d-%H%M%S)-$$"
  elif [[ "$d" = /* ]]; then
    OUT_DIR="$d"
  else
    OUT_DIR="$ROOT/$d"
  fi
  RAW_DIR="$OUT_DIR/raw"
  PLAN_TSV="$RAW_DIR/plan.tsv"
  META_TSV="$RAW_DIR/meta.tsv"
}

prescan_args() {
  local i nxt
  local -a args=("$@")
  for ((i = 0; i < ${#args[@]}; i++)); do
    case "${args[i]}" in
      --ci) CI_HINT=1 ;;
      -h | --help) HELP_REQUESTED=1 ;;
      --out)
        if (( i + 1 < ${#args[@]} )); then
          nxt="${args[i + 1]}"
          if [[ -n "$nxt" && "$nxt" != -* ]]; then
            OUT_HINT="$nxt"
          fi
        fi
        ;;
      --out=*) OUT_HINT="${args[i]#*=}" ;;
    esac
  done
}

validate_seconds() { # <value> <allow_zero 0|1>
  awk -v v="$1" -v allow0="$2" 'BEGIN {
    if (v !~ /^[0-9]+([.][0-9]+)?$/) exit 1;
    m = v * 1000;
    if (allow0 == 1) { if (m < 0) exit 1 } else { if (m < 1) exit 1 }
    exit 0
  }'
}

seconds_to_ms() {
  awk -v v="$1" 'BEGIN { printf "%d", v * 1000 }'
}

prepare_output() {
  [[ "$OUTPUT_READY" -eq 1 ]] && return 0
  if ! mkdir -p "$RAW_DIR" 2>/dev/null; then
    local msg="无法创建输出目录: $OUT_DIR"
    printf 'showcase_btree: %s\n' "$msg" >&2
    if [[ "$CI" -eq 1 ]]; then
      local esc
      esc="$(printf '%s' "$msg" | sed 's/\\/\\\\/g; s/"/\\"/g')"
      printf '{"schema":"%s","result":"FAIL","assertions_passed":0,"assertions_total":0,"duration_ms":0,"steps":[],"failures":[{"step":0,"step_name":"precheck","assertion":"output_dir_writable","expected":"输出目录可写","actual":"%s"}]}\n' \
        "$SCHEMA" "$esc"
    fi
    exit 2
  fi
  : >"$PLAN_TSV"
  : >"$META_TSV"
  OUTPUT_READY=1
}

add_plan_row() { # name kind rc wall_ms timeout_ms log_rel aux_rel note
  local note
  note="$(_meta_safe "${8:-}")"
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$NEXT_STEP_ID" "$1" "$2" "$3" "$4" "$5" "$6" "$7" "$note" >>"$PLAN_TSV"
  NEXT_STEP_ID=$((NEXT_STEP_ID + 1))
}

meta_put() {
  printf '%s\t%s\n' "$1" "$(_meta_safe "${2:-}")" >>"$META_TSV"
}

write_meta() {
  : >"$META_TSV"
  meta_put schema "$SCHEMA"
  meta_put out_dir "$OUT_DIR"
  meta_put raw_dir "$RAW_DIR"
  meta_put build_dir "${BUILD_DIR:-}"
  meta_put bench_bin "${BENCH_BIN:-}"
  meta_put bench_note "${BENCH_NOTE:-}"
  meta_put bench_fallback "$BENCH_FALLBACK"
  meta_put bench_help_ok "$BENCH_HELP_OK"
  meta_put profile "$PROFILE"
  meta_put ci "$CI"
  meta_put keep "$KEEP"
  meta_put deadline_ms "$DEADLINE_MS"
  meta_put step_timeout_ms "$STEP_TIMEOUT_MS"
  meta_put pace_ms "$PACE_MS"
  meta_put precheck_error "$PRECHECK_ERROR"
  meta_put bin_model "${TEST_MODEL_BIN:-}"
  meta_put bin_structural "${TEST_STRUCTURAL_BIN:-}"
  meta_put bin_iterator "${TEST_ITERATOR_BIN:-}"
  meta_put list_model "raw/list_model.txt"
  meta_put list_structural "raw/list_structural.txt"
  meta_put list_iterator "raw/list_iterator.txt"
  meta_put bench_workload "$BENCH_WORKLOAD"
  meta_put bench_distribution "$BENCH_DISTRIBUTION"
  meta_put bench_threads "$BENCH_THREADS"
  meta_put bench_keys "$BENCH_KEYS"
  meta_put bench_bpm_size "$BENCH_BPM_SIZE"
  meta_put bench_tombstones "$BENCH_TOMBSTONES"
  meta_put bench_duration_ms "$BENCH_DURATION_MS"
  meta_put bench_warmup_ms "$BENCH_WARMUP_MS"
  meta_put bench_repeats "$BENCH_REPEATS"
  meta_put bench_seed "$BENCH_SEED"
  meta_put bench_read_ratio "$BENCH_READ_RATIO"
  meta_put bench_write_ratio "$BENCH_WRITE_RATIO"
  meta_put bench_scan_length "$BENCH_SCAN_LENGTH"
}

emit_report() {
  DEMO_OUT_DIR="$OUT_DIR" \
    DEMO_PLAN_TSV="$PLAN_TSV" \
    DEMO_META_TSV="$META_TSV" \
    DEMO_START_MS="$START_MS" \
    DEMO_END_MS="$(_now_ms)" \
    python3 - <<'PY'
import datetime
import json
import os
import platform
import re
import sys

OUT_DIR = os.environ["DEMO_OUT_DIR"]
PLAN_PATH = os.environ["DEMO_PLAN_TSV"]
META_PATH = os.environ["DEMO_META_TSV"]
START_MS = int(os.environ["DEMO_START_MS"])
END_MS = int(os.environ["DEMO_END_MS"])
SCHEMA = "bustub-demo/btree/1"
ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")


def read_meta(path):
    meta = {}
    try:
        with open(path, encoding="utf-8") as fh:
            for line in fh:
                line = line.rstrip("\n")
                if not line:
                    continue
                key, _, value = line.partition("\t")
                meta[key] = value
    except OSError:
        pass
    return meta


META = read_meta(META_PATH)


def read_plan(path):
    rows = []
    try:
        with open(path, encoding="utf-8") as fh:
            for line in fh:
                line = line.rstrip("\n")
                if not line:
                    continue
                parts = line.split("\t")
                parts += [""] * (9 - len(parts))
                try:
                    step_id = int(parts[0])
                except ValueError:
                    step_id = 0
                try:
                    rc = int(parts[3] or "0")
                except ValueError:
                    rc = -1
                try:
                    wall_ms = int(parts[4] or "0")
                except ValueError:
                    wall_ms = 0
                try:
                    timeout_ms = int(parts[5] or "0")
                except ValueError:
                    timeout_ms = 0
                rows.append({
                    "id": step_id,
                    "name": parts[1],
                    "kind": parts[2],
                    "rc": rc,
                    "wall_ms": wall_ms,
                    "timeout_ms": timeout_ms,
                    "log_file": parts[6],
                    "aux_file": parts[7],
                    "note": parts[8],
                })
    except OSError:
        pass
    return rows


ROWS = read_plan(PLAN_PATH)


class Step:
    def __init__(self, row):
        self.id = row["id"]
        self.name = row["name"]
        self.kind = row["kind"]
        self.duration_ms = row["wall_ms"]
        self.observations = {}
        self.assertions = []

    def check(self, name, ok, expected, actual):
        self.assertions.append({
            "name": name,
            "ok": bool(ok),
            "expected": "" if expected is None else str(expected),
            "actual": "" if actual is None else str(actual),
        })

    def to_dict(self):
        ok = bool(self.assertions) and all(a["ok"] for a in self.assertions)
        return {
            "id": self.id,
            "name": self.name,
            "kind": self.kind,
            "ok": ok,
            "duration_ms": self.duration_ms,
            "observations": self.observations,
            "assertions": self.assertions,
        }


def strip_ansi(text):
    return ANSI_RE.sub("", text)


def dig(obj, *keys, default=None):
    cur = obj
    for key in keys:
        if not isinstance(cur, dict) or key not in cur:
            return default
        cur = cur[key]
    return cur


def is_num(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def num_or_zero(value):
    return value if is_num(value) else 0


def fmt_num(value, digits=2):
    if not is_num(value):
        return "n/a"
    return f"{value:,.{digits}f}"


def fmt_pct(value):
    if not is_num(value):
        return "n/a"
    return f"{value:+.1f}%"


def fmt_ns_ms(value):
    if not is_num(value):
        return "n/a"
    return f"{value / 1e6:.3f} ms"


def md_cell(value, limit=220):
    text = "" if value is None else str(value)
    text = text.replace("\r", " ").replace("\n", " ").replace("|", "\\|")
    if len(text) > limit:
        text = text[: limit - 1] + "…"
    return text


def parse_gtest_list(path):
    cases = []
    suite = None
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            for raw in fh:
                line = raw.rstrip("\n")
                if not line.strip():
                    continue
                if not line.startswith(" "):
                    stripped = line.strip()
                    suite = stripped[:-1] if stripped.endswith(".") else None
                    continue
                if suite is None:
                    continue
                stripped = line.strip()
                if not stripped or stripped.startswith("#"):
                    continue
                cases.append(f"{suite}.{stripped.split()[0]}")
    except OSError:
        return None
    return cases


def parse_gtest_log(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            text = strip_ansi(fh.read())
    except OSError:
        return None
    ran_match = re.search(r"\[==========\]\s+(\d+)\s+tests?\s+from\s+\d+\s+test\s+(?:suites?|cases?)\s+ran\.", text)
    passed_match = re.search(r"\[  PASSED  \]\s+(\d+)\s+tests?\.", text)
    failed_match = re.search(r"\[  FAILED  \]\s+(\d+)\s+tests?, listed below", text)
    skipped_match = re.search(r"\[  SKIPPED  \]\s+(\d+)\s+tests?, listed below", text)
    elapsed_match = re.search(r"ran\.\s+\((\d+)\s+ms total\)", text)
    ok_cases = re.findall(r"^\[\s+OK \]\s+(\S+)\s+\(", text, re.M)
    failed_cases = re.findall(r"^\[\s+FAILED \]\s+(\S+)\s+\(", text, re.M)
    return {
        "ran": int(ran_match.group(1)) if ran_match else None,
        "passed": int(passed_match.group(1)) if passed_match else None,
        "failed": int(failed_match.group(1)) if failed_match else (len(failed_cases) or None),
        "skipped": int(skipped_match.group(1)) if skipped_match else 0,
        "elapsed_ms": int(elapsed_match.group(1)) if elapsed_match else None,
        "ok_cases": ok_cases,
        "failed_cases": failed_cases,
    }


def build_precheck_step(row):
    step = Step(row)
    build_dir = META.get("build_dir", "")
    bin_map = {k: META.get(f"bin_{k}", "") for k in ("model", "structural", "iterator")}
    step.check("build_dir_exists", os.path.isdir(build_dir), "构建目录存在", build_dir)
    step.check(
        "gtest_binaries_executable",
        all(bin_map.values()) and all(os.access(p, os.X_OK) for p in bin_map.values()),
        "3 个并发测试二进制可执行",
        json.dumps(bin_map, ensure_ascii=False),
    )
    bench_bin = META.get("bench_bin", "")
    step.check(
        "benchmark_binary_executable",
        bool(bench_bin) and os.access(bench_bin, os.X_OK),
        "bustub-btree-bench 可执行",
        bench_bin or "(none)",
    )
    step.check(
        "benchmark_supports_concurrency_modes",
        META.get("bench_help_ok") == "1",
        "--help 包含 --concurrency-mode 与 --json",
        "yes" if META.get("bench_help_ok") == "1" else "no",
    )
    listed = {}
    for key in ("model", "structural", "iterator"):
        rel = META.get(f"list_{key}", "")
        cases = parse_gtest_list(os.path.join(OUT_DIR, rel)) if rel else None
        listed[key] = len(cases) if cases else 0
    step.check(
        "gtest_lists_nonempty",
        all(v > 0 for v in listed.values()),
        "每个 gtest 二进制至少列出 1 个用例",
        json.dumps(listed),
    )
    step.observations = {
        "build_dir": build_dir,
        "bench_bin": bench_bin,
        "bench_fallback": META.get("bench_fallback") == "1",
        "bench_note": META.get("bench_note", ""),
        "gtest_bins": bin_map,
        "gtest_listed_counts": listed,
        "gtest_profile": META.get("profile", ""),
        "python": platform.python_version(),
        "platform": platform.platform(),
        "cpu_count": os.cpu_count(),
    }
    return step


def build_precheck_error_step(row):
    step = Step(row)
    message = META.get("precheck_error", "") or row["note"] or "预检失败"
    step.check("precheck", False, "参数与构建预检通过", message)
    step.observations = {"stage": "precheck", "error": message, "build_dir": META.get("build_dir", "")}
    return step


def build_gtest_step(row):
    step = Step(row)
    key = row["name"][len("gtest_"):] if row["name"].startswith("gtest_") else row["name"]
    list_rel = META.get(f"list_{key}", row["aux_file"])
    list_path = os.path.join(OUT_DIR, list_rel) if list_rel else ""
    listed_cases = parse_gtest_list(list_path) if list_path else None
    log_path = os.path.join(OUT_DIR, row["log_file"]) if row["log_file"] else ""
    run = parse_gtest_log(log_path) if log_path else None
    listed = sorted(listed_cases) if listed_cases else []
    ok_cases = sorted(run["ok_cases"]) if run else []
    bad_cases = sorted(run["failed_cases"]) if run else []
    executed_names = sorted(ok_cases + bad_cases)
    ran = run["ran"] if run and run["ran"] is not None else 0
    passed = run["passed"] if run and run["passed"] is not None else 0
    failed = run["failed"] if run and run["failed"] is not None else 0
    skipped = run["skipped"] if run and run["skipped"] is not None else 0
    rc_ok = row["rc"] == 0 and bool(row["log_file"]) and run is not None
    step.check(
        "gtest_exit_code_zero",
        rc_ok,
        "rc=0 且输出可解析",
        f"rc={row['rc']}" + (" (timeout)" if row["rc"] in (124, 137) else ""),
    )
    names_match = bool(listed) and listed == executed_names
    count_match = bool(listed) and ran == len(listed)
    step.check(
        "gtest_all_listed_cases_executed",
        names_match and count_match,
        f"列出 {len(listed)} 个用例全部执行且名字一致",
        f"ran={ran}, listed={len(listed)}, names_match={names_match}",
    )
    all_passed = bool(listed) and ran > 0 and passed == ran and failed == 0 and skipped == 0 and len(ok_cases) == ran
    step.check(
        "gtest_all_executed_cases_passed",
        all_passed,
        "passed == executed > 0，failed=0，skipped=0",
        f"passed={passed}, executed={ran}, failed={failed}, skipped={skipped}",
    )
    step.check(
        "gtest_no_failed_cases",
        run is not None and run["ran"] is not None and not bad_cases,
        "0 个失败用例",
        f"failed_cases={bad_cases}" if run else "gtest 输出不可解析",
    )
    step.observations = {
        "binary": META.get(f"bin_{key}", ""),
        "profile": META.get("profile", ""),
        "concurrency_mode": "crabbing",
        "listed_cases": len(listed),
        "executed_cases": ran,
        "passed_cases": passed,
        "failed_cases": failed,
        "passed_case_names": ok_cases,
        "gtest_elapsed_ms": run["elapsed_ms"] if run else None,
        "wall_ms": row["wall_ms"],
        "timeout_ms": row["timeout_ms"],
    }
    if row["rc"] in (124, 137):
        step.observations["timeout"] = True
    return step


BENCH_DOCS = {}


def round_errors_zero(r):
    if not isinstance(r, dict):
        return False
    ec = r.get("error_counts")
    if not isinstance(ec, dict) or ec.get("total") != 0:
        return False
    if any(is_num(v) and v != 0 for v in ec.values()):
        return False
    return (
        dig(r, "setup", "failures", default=0) == 0
        and dig(r, "warmup", "validation_failures", default=0) == 0
        and dig(r, "measurement", "validation_failures", default=0) == 0
    )


def build_bench_step(row):
    mode = (row["note"] or row["name"].replace("bench_", "")).split()[0]
    step = Step(row)
    json_rel = row["aux_file"]
    json_path = os.path.join(OUT_DIR, json_rel) if json_rel else ""
    doc = None
    load_err = ""
    if json_path:
        try:
            with open(json_path, encoding="utf-8") as fh:
                doc = json.load(fh)
        except Exception as exc:  # noqa: BLE001
            load_err = f"{type(exc).__name__}: {exc}"
    else:
        load_err = "no json path"
    BENCH_DOCS[mode] = doc if isinstance(doc, dict) else None
    rc_ok = row["rc"] == 0
    step.check(
        f"bench_{mode}_exit_code_zero",
        rc_ok,
        "rc=0",
        f"rc={row['rc']}" + (" (timeout)" if row["rc"] in (124, 137) else ""),
    )
    schema_ok = isinstance(doc, dict) and doc.get("schema") == "bustub-btree-bench/v1"
    step.check(
        f"bench_{mode}_json_valid",
        schema_ok,
        "本次运行新生成且 schema=bustub-btree-bench/v1",
        f"path={json_rel}, schema={doc.get('schema') if isinstance(doc, dict) else load_err or 'missing'}",
    )
    bmeta = doc.get("metadata", {}) if isinstance(doc, dict) else {}
    if not isinstance(bmeta, dict):
        bmeta = {}
    mode_ok = (
        bmeta.get("concurrency_mode_cli") == mode
        and bmeta.get("concurrency_mode_env") == mode
    )
    step.check(
        f"bench_{mode}_mode_recorded",
        mode_ok,
        f"metadata 中 cli/env 模式均为 {mode}",
        f"cli={bmeta.get('concurrency_mode_cli')}, env={bmeta.get('concurrency_mode_env')}",
    )
    cfg = doc.get("config", {}) if isinstance(doc, dict) else {}
    if not isinstance(cfg, dict):
        cfg = {}
    expected_cfg = {
        "workload": META.get("bench_workload", ""),
        "distribution": META.get("bench_distribution", ""),
        "threads_total": int(META.get("bench_threads", "0") or 0),
        "keys": int(META.get("bench_keys", "0") or 0),
        "bpm_size": int(META.get("bench_bpm_size", "0") or 0),
        "tombstones_requested": int(META.get("bench_tombstones", "0") or 0),
        "tombstones_effective_capacity": int(META.get("bench_tombstones", "0") or 0),
        "duration_ms_per_round": int(META.get("bench_duration_ms", "0") or 0),
        "warmup_ms_per_round": int(META.get("bench_warmup_ms", "0") or 0),
        "repeats": int(META.get("bench_repeats", "0") or 0),
        "base_seed": META.get("bench_seed", ""),
        "scan_length": int(META.get("bench_scan_length", "0") or 0),
    }
    ratios = cfg.get("ratios_percent", {})
    if not isinstance(ratios, dict):
        ratios = {}
    ratios_ok = (
        ratios.get("read") == int(META.get("bench_read_ratio", "0") or 0)
        and ratios.get("write") == int(META.get("bench_write_ratio", "0") or 0)
        and ratios.get("scan") == 0
    )
    cfg_ok = isinstance(doc, dict) and all(cfg.get(k) == v for k, v in expected_cfg.items()) and ratios_ok
    cfg_actual = {k: cfg.get(k) for k in expected_cfg}
    step.check(
        f"bench_{mode}_config_matches_requested",
        cfg_ok,
        "write-heavy / uniform / 8 threads(2R+6W) / 100k keys / bpm=1024 / tombstones=0 / "
        "1500ms+300ms / repeats=1 / seed=424242 / scan-length=256",
        json.dumps(cfg_actual, ensure_ascii=False) + f", ratios={json.dumps(ratios, ensure_ascii=False)}",
    )
    summary = doc.get("summary", {}) if isinstance(doc, dict) else {}
    if not isinstance(summary, dict):
        summary = {}
    rounds = doc.get("rounds", []) if isinstance(doc, dict) else []
    if not isinstance(rounds, list):
        rounds = []
    repeats = int(META.get("bench_repeats", "1") or 1)
    rounds_ok = (
        bool(rounds)
        and len(rounds) == repeats
        and summary.get("rounds") == len(rounds)
        and summary.get("rounds_passed") == len(rounds)
        and summary.get("all_rounds_passed") is True
        and all(isinstance(r, dict) and r.get("passed") is True for r in rounds)
    )
    step.check(
        f"bench_{mode}_all_rounds_passed",
        rounds_ok,
        f"{repeats} 轮全部 passed=true",
        f"rounds={len(rounds)}, rounds_passed={summary.get('rounds_passed')}, "
        f"all_rounds_passed={summary.get('all_rounds_passed')}",
    )
    verifications = [r.get("verification", {}) if isinstance(r, dict) else {} for r in rounds]
    ver_ok = (
        bool(rounds)
        and len(verifications) == len(rounds)
        and all(
            isinstance(v, dict)
            and v.get("performed") is True
            and v.get("passed") is True
            and v.get("validation_failures") == 0
            for v in verifications
        )
        and summary.get("total_validation_failures") == 0
    )
    step.check(
        f"bench_{mode}_verification_passed",
        ver_ok,
        "每轮 verify performed=true & passed=true & validation_failures=0；"
        "summary.total_validation_failures=0",
        f"performed={[v.get('performed') for v in verifications]}, "
        f"passed={[v.get('passed') for v in verifications]}, "
        f"validation_failures={[v.get('validation_failures') for v in verifications]}, "
        f"summary.total_validation_failures={summary.get('total_validation_failures')}",
    )
    keys = int(META.get("bench_keys", "0") or 0)
    point_checks = sum(num_or_zero(v.get("point_checks")) for v in verifications)
    iter_entries = sum(num_or_zero(v.get("iterator_entries")) for v in verifications)
    expected_live = sum(num_or_zero(v.get("expected_live_nonchurn")) for v in verifications)
    coverage_ok = bool(rounds) and all(
        isinstance(v, dict)
        and v.get("point_checks") == keys
        and isinstance(v.get("iterator_entries"), int)
        and not isinstance(v.get("iterator_entries"), bool)
        and v.get("iterator_entries") > 0
        and v.get("iterator_entries") == v.get("expected_live_nonchurn")
        for v in verifications
    )
    step.check(
        f"bench_{mode}_verification_coverage",
        coverage_ok,
        f"每轮 point_checks={keys}，iterator_entries>0 且等于 expected_live_nonchurn",
        f"point_checks={point_checks}, iterator_entries={iter_entries}, "
        f"expected_live_nonchurn={expected_live}",
    )
    err_ok = bool(rounds) and all(round_errors_zero(r) for r in rounds)
    step.check(
        f"bench_{mode}_zero_errors",
        err_ok,
        "setup / warmup / measurement / verification 错误计数均为 0",
        f"error_counts={[r.get('error_counts') if isinstance(r, dict) else None for r in rounds]}",
    )
    tp = summary.get("throughput_ops_per_sec", {})
    lat = summary.get("latency_ns", {})
    total_ops = dig(tp, "total", "median")
    read_ops = dig(tp, "read", "median")
    write_ops = dig(tp, "write", "median")
    write_p99 = dig(lat, "write", "p99", "median")
    read_p99 = dig(lat, "read", "p99", "median")
    positive_ok = all(is_num(v) and v > 0 for v in (total_ops, read_ops, write_ops))
    step.check(
        f"bench_{mode}_throughput_positive",
        positive_ok,
        "total / read / write 吞吐均 > 0",
        f"total={fmt_num(total_ops)}, read={fmt_num(read_ops)}, write={fmt_num(write_ops)} ops/s",
    )
    step.observations = {
        "mode": mode,
        "binary": META.get("bench_bin", ""),
        "json": json_rel,
        "log": row["log_file"],
        "rounds": len(rounds),
        "seed": rounds[0].get("seed") if rounds and isinstance(rounds[0], dict) else None,
        "elapsed_ms": dig(summary, "elapsed_ms", "median"),
        "total_ops_per_sec": total_ops,
        "read_ops_per_sec": read_ops,
        "write_ops_per_sec": write_ops,
        "write_p99_ns": write_p99,
        "read_p99_ns": read_p99,
        "verification": {
            "performed": [v.get("performed") for v in verifications],
            "passed": [v.get("passed") for v in verifications],
            "point_checks": point_checks,
            "iterator_entries": iter_entries,
            "expected_live_nonchurn": expected_live,
            "total_validation_failures": summary.get("total_validation_failures"),
        },
        "wall_ms": row["wall_ms"],
        "timeout_ms": row["timeout_ms"],
    }
    return step


def metrics_from_doc(doc):
    if not isinstance(doc, dict):
        return None
    try:
        tp = doc["summary"]["throughput_ops_per_sec"]
        lat = doc["summary"]["latency_ns"]
        values = (
            float(tp["total"]["median"]),
            float(tp["read"]["median"]),
            float(tp["write"]["median"]),
            float(lat["write"]["p99"]["median"]),
            float(lat["read"]["p99"]["median"]),
        )
    except Exception:  # noqa: BLE001
        return None
    return values if all(is_num(v) for v in values) else None


def doc_valid(doc):
    if not isinstance(doc, dict) or metrics_from_doc(doc) is None:
        return False
    summary = doc.get("summary", {})
    rounds = doc.get("rounds", [])
    if not isinstance(summary, dict) or not isinstance(rounds, list) or not rounds:
        return False
    if summary.get("all_rounds_passed") is not True or summary.get("total_validation_failures") != 0:
        return False
    if summary.get("rounds_passed") != len(rounds):
        return False
    for r in rounds:
        if not isinstance(r, dict) or r.get("passed") is not True:
            return False
        v = r.get("verification", {})
        if (
            not isinstance(v, dict)
            or v.get("performed") is not True
            or v.get("passed") is not True
            or v.get("validation_failures") != 0
        ):
            return False
        ec = r.get("error_counts", {})
        if not isinstance(ec, dict) or ec.get("total") != 0:
            return False
    return True


def build_compare_step(row):
    step = Step(row)
    g = BENCH_DOCS.get("global")
    c = BENCH_DOCS.get("crabbing")
    g_ok = doc_valid(g)
    c_ok = doc_valid(c)
    both_ok = g_ok and c_ok
    step.check(
        "both_modes_have_valid_benchmark_results",
        both_ok,
        "global 与 crabbing 两侧基准 JSON 均有效且 verify/errors/rounds 全部通过",
        f"global_valid={g_ok}, crabbing_valid={c_ok}",
    )
    cfg_identical = both_ok and g.get("config") == c.get("config")
    step.check(
        "benchmark_configs_identical",
        cfg_identical,
        "global 与 crabbing 的 config 完全一致",
        "identical" if cfg_identical else "config 不一致或至少一侧结果不可用",
    )
    names = (
        "crabbing_write_throughput_gt_global",
        "crabbing_write_p99_lt_global",
        "crabbing_clear_write_gain_ge_1.25x",
    )
    if both_ok:
        gm = metrics_from_doc(g)
        cm = metrics_from_doc(c)
        g_total, g_read, g_write, g_wp99, g_rp99 = gm
        c_total, c_read, c_write, c_wp99, c_rp99 = cm
        write_speed = c_write / g_write if g_write > 0 else None
        p99_reduce = g_wp99 / c_wp99 if c_wp99 > 0 else None
        total_speed = c_total / g_total if g_total > 0 else None
        read_speed = c_read / g_read if g_read > 0 else None
        step.observations = {
            "global": {
                "total_ops_per_sec": g_total,
                "read_ops_per_sec": g_read,
                "write_ops_per_sec": g_write,
                "write_p99_ns": g_wp99,
                "read_p99_ns": g_rp99,
            },
            "crabbing": {
                "total_ops_per_sec": c_total,
                "read_ops_per_sec": c_read,
                "write_ops_per_sec": c_write,
                "write_p99_ns": c_wp99,
                "read_p99_ns": c_rp99,
            },
            "write_throughput_speedup": write_speed,
            "write_throughput_change_pct": (
                (c_write / g_write - 1.0) * 100.0 if g_write > 0 else None
            ),
            "write_p99_reduction": p99_reduce,
            "write_p99_change_pct": (
                (c_wp99 / g_wp99 - 1.0) * 100.0 if g_wp99 > 0 else None
            ),
            "total_throughput_speedup": total_speed,
            "total_throughput_change_pct": (
                (c_total / g_total - 1.0) * 100.0 if g_total > 0 else None
            ),
            "read_throughput_speedup": read_speed,
            "read_throughput_change_pct": (
                (c_read / g_read - 1.0) * 100.0 if g_read > 0 else None
            ),
            "gain_threshold": "write throughput >= 1.25x OR write p99 reduction >= 1.25x",
        }
        step.check(
            names[0],
            c_write > g_write,
            "crabbing 写吞吐 > global 写吞吐",
            f"{fmt_num(g_write)} -> {fmt_num(c_write)} ops/s "
            + (f"({write_speed:.2f}x)" if write_speed is not None else "(n/a)"),
        )
        step.check(
            names[1],
            c_wp99 < g_wp99,
            "crabbing 写 p99 < global 写 p99",
            f"{fmt_num(g_wp99, 0)} -> {fmt_num(c_wp99, 0)} ns "
            + (f"({p99_reduce:.2f}x lower)" if p99_reduce is not None else "(n/a)"),
        )
        clear = (write_speed is not None and write_speed >= 1.25) or (
            p99_reduce is not None and p99_reduce >= 1.25
        )
        step.check(
            names[2],
            clear,
            "写吞吐或写 p99 至少一项改善 >= 1.25x",
            f"write_throughput={fmt_num(write_speed)}x, write_p99={fmt_num(p99_reduce)}x",
        )
    else:
        for name in names:
            step.check(name, False, "需要两侧有效基准结果", "至少一侧基准结果不可用，无法比较")
        step.observations = {
            "error": "至少一侧基准结果不可用，无法比较",
            "global_valid": g_ok,
            "crabbing_valid": c_ok,
        }
    return step


steps = []
for plan_row in ROWS:
    kind = plan_row["kind"]
    if kind == "precheck":
        steps.append(build_precheck_step(plan_row))
    elif kind == "precheck_error":
        steps.append(build_precheck_error_step(plan_row))
    elif kind == "gtest":
        steps.append(build_gtest_step(plan_row))
    elif kind == "bench":
        steps.append(build_bench_step(plan_row))
    elif kind == "compare":
        steps.append(build_compare_step(plan_row))
    else:
        unknown = Step(plan_row)
        unknown.check("known_step_kind", False, "可识别的步骤类型", f"unknown kind={kind}")
        steps.append(unknown)

step_dicts = [step.to_dict() for step in steps]
assertions_total = sum(len(s["assertions"]) for s in step_dicts)
assertions_passed = sum(
    1 for s in step_dicts for a in s["assertions"] if a["ok"]
)
failures = []
for s in step_dicts:
    for a in s["assertions"]:
        if not a["ok"]:
            failures.append({
                "step": s["id"],
                "step_name": s["name"],
                "assertion": a["name"],
                "expected": a["expected"],
                "actual": a["actual"],
            })

all_ok = bool(step_dicts) and all(s["ok"] for s in step_dicts)
precheck_error = META.get("precheck_error", "")
exit_code = 2 if precheck_error else (0 if all_ok else 1)
result = "PASS" if exit_code == 0 else "FAIL"
duration_ms = max(0, END_MS - START_MS)
started_at = datetime.datetime.fromtimestamp(START_MS / 1000.0).astimezone().isoformat(timespec="seconds")

comparison_obs = None
for s in step_dicts:
    if s["kind"] == "compare":
        comparison_obs = s["observations"]
        break

boundaries = [
    "B+ 树并发专项：进程内多线程 gtest + 进程内基准；不是复制层真实进程 e2e，"
    "不启动 bustub-replica / SQL 客户端，也不验证 Raft、网络或磁盘复制。",
    "global = 保留的旧整树 shared_mutex 基线；crabbing = 悲观读写 latch crabbing，"
    "不是 OLC（本脚本不展示 OLC；olc 选项实际仍走 crabbing）。",
    f"gtest 显式设置 BUSTUB_BTREE_CONCURRENCY_MODE=crabbing、"
    f"BTREE_TEST_PROFILE={META.get('profile', '')}，并传 --gtest_filter='*'；"
    "smoke 仅把 ScaleTestOps 减半，不减少用例。",
    "基准每模式只跑 1 轮、固定 seed、未 pin CPU；结果由本次调用现场写入 "
    "raw/bench_*.json（运行前先删除旧文件），不读取历史 artifact。",
    "未运行：tombstone 并发专项、soak、事务索引适配层、ASan/TSan/UBSan、复制层 e2e。",
]
if META.get("bench_fallback") == "1":
    boundaries.append("基准二进制回退说明：" + META.get("bench_note", ""))

doc = {
    "schema": SCHEMA,
    "result": result,
    "exit_code": exit_code,
    "scope": "btree-in-process",
    "is_replication_e2e": False,
    "description": "B+ 树并发专项展示：in-process 多线程 gtest + 进程内 global/crabbing 基准；"
    "不是复制层真实进程 e2e。",
    "started_at": started_at,
    "duration_ms": duration_ms,
    "assertions_passed": assertions_passed,
    "assertions_total": assertions_total,
    "steps": step_dicts,
    "failures": failures,
    "precheck_error": precheck_error,
    "build_dir": META.get("build_dir", ""),
    "bench_bin": META.get("bench_bin", ""),
    "bench_note": META.get("bench_note", ""),
    "bench_fallback": META.get("bench_fallback") == "1",
    "profile": META.get("profile", ""),
    "concurrency_modes": ["global", "crabbing"],
    "benchmark": {
        "workload": META.get("bench_workload", ""),
        "distribution": META.get("bench_distribution", ""),
        "threads": int(META.get("bench_threads", "0") or 0),
        "keys": int(META.get("bench_keys", "0") or 0),
        "bpm_size": int(META.get("bench_bpm_size", "0") or 0),
        "duration_ms": int(META.get("bench_duration_ms", "0") or 0),
        "warmup_ms": int(META.get("bench_warmup_ms", "0") or 0),
        "repeats": int(META.get("bench_repeats", "0") or 0),
        "seed": META.get("bench_seed", ""),
        "tombstones": int(META.get("bench_tombstones", "0") or 0),
        "scan_length": int(META.get("bench_scan_length", "0") or 0),
        "fresh_results_from_this_run": True,
        "comparison": comparison_obs,
    },
    "boundary": boundaries,
    "artifacts": {
        "out_dir": OUT_DIR,
        "demo_json": os.path.join(OUT_DIR, "demo.json"),
        "summary_md": os.path.join(OUT_DIR, "summary.md"),
        "raw_dir": os.path.join(OUT_DIR, "raw"),
        "plan_tsv": PLAN_PATH,
        "meta_tsv": META_PATH,
    },
    "ci": META.get("ci") == "1",
    "keep": META.get("keep") == "1",
    "deadline_ms": int(META.get("deadline_ms", "0") or 0),
    "step_timeout_ms": int(META.get("step_timeout_ms", "0") or 0),
}

# ---------------------------------------------------------------------------
# summary.md
# ---------------------------------------------------------------------------


def step_brief(s):
    kind = s["kind"]
    obs = s["observations"]
    if kind == "precheck":
        return (
            f"BUILD_DIR=`{obs.get('build_dir', '')}`；bench_fallback={obs.get('bench_fallback')}；"
            f"profile={obs.get('gtest_profile', '')}"
        )
    if kind == "precheck_error":
        return obs.get("error", "")
    if kind == "gtest":
        return (
            f"{obs.get('passed_cases', '?')}/{obs.get('executed_cases', '?')} 用例通过"
            f"（列出 {obs.get('listed_cases', '?')}）；gtest={obs.get('gtest_elapsed_ms', 'n/a')} ms"
        )
    if kind == "bench":
        ver = obs.get("verification", {})
        return (
            f"write={fmt_num(obs.get('write_ops_per_sec'))} ops/s；"
            f"write p99={fmt_num(obs.get('write_p99_ns'), 0)} ns；"
            f"verify passed={ver.get('passed')}"
        )
    if kind == "compare":
        return (
            f"写吞吐 ×{fmt_num(obs.get('write_throughput_speedup'))}；"
            f"写 p99 ×{fmt_num(obs.get('write_p99_reduction'))}；"
            f"总吞吐 ×{fmt_num(obs.get('total_throughput_speedup'))}"
        )
    return ""


lines = []
lines.append("# B+ 树并发专项展示（in-process 测试 + 基准）")
lines.append("")
lines.append(
    "> 范围：这是 **B+ 树并发专项**验证（进程内多线程 gtest + 进程内基准），"
    "**不是复制层真实进程 e2e**；不启动 `bustub-replica` / SQL 客户端。"
)
lines.append("")
lines.append(f"- 结果: **{result}**（exit_code={exit_code}）")
lines.append(f"- 断言: {assertions_passed}/{assertions_total} 通过")
lines.append(f"- 总耗时: {duration_ms / 1000.0:.2f} s")
lines.append(f"- 开始时间: {started_at}")
lines.append(f"- 构建目录: `{META.get('build_dir', '')}`")
lines.append(f"- gtest profile: `{META.get('profile', '')}`（显式 `BUSTUB_BTREE_CONCURRENCY_MODE=crabbing`）")
lines.append(f"- 基准二进制: `{META.get('bench_bin', '')}`")
if META.get("bench_note"):
    lines.append(f"- 基准二进制说明: {META.get('bench_note', '')}")
lines.append(f"- 运行环境: {platform.platform()}；Python {platform.python_version()}；逻辑核 {os.cpu_count()}")
lines.append(f"- 输出目录: `{OUT_DIR}`")
if precheck_error:
    lines.append(f"- 预检错误: {precheck_error}")
lines.append("")
lines.append("## 步骤")
lines.append("")
lines.append("| # | 步骤 | 类型 | 结果 | 耗时 | 关键观测 |")
lines.append("|---:|---|---|---|---:|---|")
for s in step_dicts:
    lines.append(
        f"| {s['id']} | `{s['name']}` | {s['kind']} | {'PASS' if s['ok'] else 'FAIL'} | "
        f"{s['duration_ms'] / 1000.0:.2f}s | {md_cell(step_brief(s))} |"
    )
lines.append("")

lines.append("## 并发正确性（gtest，进程内多线程）")
lines.append("")
lines.append(
    f"统一显式设置 `BUSTUB_BTREE_CONCURRENCY_MODE=crabbing`、`BTREE_TEST_PROFILE={META.get('profile', '')}`，"
    "并传 `--gtest_filter='*'` 覆盖外部过滤；每个二进制列出/执行的用例数由日志解析。"
)
lines.append("")
lines.append("| 步骤 | 二进制 | 列出 | 执行 | 通过 | 失败 | gtest 耗时 | wall | 通过用例 |")
lines.append("|---|---|---:|---:|---:|---:|---:|---:|---|")
for s in step_dicts:
    if s["kind"] != "gtest":
        continue
    obs = s["observations"]
    cases = "、".join(f"`{c}`" for c in obs.get("passed_case_names", [])) or "—"
    elapsed = obs.get("gtest_elapsed_ms")
    lines.append(
        f"| `{s['name']}` | `{os.path.basename(obs.get('binary', ''))}` | {obs.get('listed_cases', 0)} | "
        f"{obs.get('executed_cases', 0)} | {obs.get('passed_cases', 0)} | {obs.get('failed_cases', 0)} | "
        f"{str(elapsed) + ' ms' if is_num(elapsed) else 'n/a'} | {s['duration_ms'] / 1000.0:.2f}s | {md_cell(cases, 400)} |"
    )
lines.append("")

lines.append("## 基准对比（本次现场运行，非历史 artifact）")
lines.append("")
lines.append(
    "- 参数：`--workload write-heavy --distribution uniform --threads 8 --keys 100000 "
    "--bpm-size 1024 --tombstones 0 --warmup-ms 300 --duration-ms 1500 --repeats 1 "
    "--seed 424242 --scan-length 256`（2 读线程 + 6 写线程）。"
)
lines.append(
    "- 每个模式运行前删除同名 JSON，再以 `--concurrency-mode <mode> --json` "
    "现场生成；报表中的数字直接解析自本次生成的 JSON（verify 为每轮计时结束后的全量点查 + 迭代遍历）。"
)
lines.append("")
lines.append("| 模式 | 总吞吐 ops/s | 读 ops/s | 写 ops/s | 写 p99 (ns) | 写 p99 (ms) | 读 p99 (ms) | 轮次通过 | 校验（performed/passed/failures/points/entries） |")
lines.append("|---|---:|---:|---:|---:|---:|---:|---|---|")
bench_obs = {}
for s in step_dicts:
    if s["kind"] == "bench":
        mode = s["observations"].get("mode")
        if mode:
            bench_obs[mode] = s["observations"]
for mode in ("global", "crabbing"):
    obs = bench_obs.get(mode)
    if not obs:
        lines.append(f"| {mode} | n/a | n/a | n/a | n/a | n/a | n/a | — | 本次未取得有效基准结果 |")
        continue
    ver = obs.get("verification", {})
    lines.append(
        f"| {mode} | {fmt_num(obs.get('total_ops_per_sec'))} | {fmt_num(obs.get('read_ops_per_sec'))} | "
        f"{fmt_num(obs.get('write_ops_per_sec'))} | {fmt_num(obs.get('write_p99_ns'), 0)} | "
        f"{fmt_num((obs.get('write_p99_ns') or 0) / 1e6 if is_num(obs.get('write_p99_ns')) else None, 3)} | "
        f"{fmt_num((obs.get('read_p99_ns') or 0) / 1e6 if is_num(obs.get('read_p99_ns')) else None, 3)} | "
        f"{obs.get('rounds', 'n/a')} | "
        f"{ver.get('performed')}/{ver.get('passed')}/{ver.get('total_validation_failures')}/"
        f"{ver.get('point_checks')}/{ver.get('iterator_entries')} |"
    )
lines.append("")
comp = comparison_obs or {}
if isinstance(comp.get("global"), dict) and isinstance(comp.get("crabbing"), dict):
    g = comp["global"]
    c = comp["crabbing"]
    lines.append(
        f"- **写吞吐**：{fmt_num(g.get('write_ops_per_sec'))} → {fmt_num(c.get('write_ops_per_sec'))} ops/s"
        f"（**×{fmt_num(comp.get('write_throughput_speedup'))}**，{fmt_pct(comp.get('write_throughput_change_pct'))}）"
    )
    lines.append(
        f"- **写 p99**：{fmt_ns_ms(g.get('write_p99_ns'))} → {fmt_ns_ms(c.get('write_p99_ns'))}"
        f"（降低到 1/{fmt_num(comp.get('write_p99_reduction'))}，{fmt_pct(comp.get('write_p99_change_pct'))}）"
    )
    lines.append(
        f"- **总吞吐**：{fmt_num(g.get('total_ops_per_sec'))} → {fmt_num(c.get('total_ops_per_sec'))} ops/s"
        f"（×{fmt_num(comp.get('total_throughput_speedup'))}，{fmt_pct(comp.get('total_throughput_change_pct'))}）"
    )
    lines.append(
        f"- **读吞吐**：{fmt_num(g.get('read_ops_per_sec'))} → {fmt_num(c.get('read_ops_per_sec'))} ops/s"
        f"（×{fmt_num(comp.get('read_throughput_speedup'))}，{fmt_pct(comp.get('read_throughput_change_pct'))}）；"
        "写者并行后与读者争用页面/缓存，读吞吐变化属于观测项。"
    )
    lines.append(
        f"- **验收阈值**：写吞吐或写 p99 至少一项改善 ≥ 1.25x；本次分别 "
        f"×{fmt_num(comp.get('write_throughput_speedup'))} / ×{fmt_num(comp.get('write_p99_reduction'))}。"
    )
else:
    lines.append("- 两侧基准结果不完整，无法给出对比。")
lines.append("")

lines.append("## 断言明细")
lines.append("")
lines.append("| 步骤 | 断言 | 结果 | 期望 | 实际 |")
lines.append("|---|---|---|---|---|")
for s in step_dicts:
    for a in s["assertions"]:
        lines.append(
            f"| `{s['name']}` | `{a['name']}` | {'PASS' if a['ok'] else 'FAIL'} | "
            f"{md_cell(a['expected'])} | {md_cell(a['actual'])} |"
        )
lines.append("")

if failures:
    lines.append("## 失败断言")
    lines.append("")
    for f in failures:
        lines.append(
            f"- `{f['step_name']}` / `{f['assertion']}`：期望 `{md_cell(f['expected'])}`，"
            f"实际 `{md_cell(f['actual'])}`"
        )
    lines.append("")

lines.append("## 边界与未覆盖")
lines.append("")
for item in boundaries:
    lines.append(f"- {item}")
lines.append("")
lines.append("## 产物（本次运行现场）")
lines.append("")
lines.append(f"- `{os.path.join(OUT_DIR, 'demo.json')}`（schema=`{SCHEMA}`）")
lines.append(f"- `{os.path.join(OUT_DIR, 'summary.md')}`")
lines.append(f"- `{os.path.join(OUT_DIR, 'raw')}/`：`plan.tsv`、`meta.tsv`、`list_*.txt`、`test_*.log`、`bench_*.json`、`bench_*.log`")
summary_text = "\n".join(lines) + "\n"

try:
    with open(os.path.join(OUT_DIR, "demo.json"), "w", encoding="utf-8") as fh:
        json.dump(doc, fh, ensure_ascii=False, indent=2)
        fh.write("\n")
    with open(os.path.join(OUT_DIR, "summary.md"), "w", encoding="utf-8") as fh:
        fh.write(summary_text)
except OSError as exc:
    sys.stderr.write(f"showcase_btree: 写入报告失败: {exc}\n")
    sys.exit(2)

if META.get("ci") == "1":
    sys.stdout.write(json.dumps(doc, ensure_ascii=False, separators=(",", ":")) + "\n")
else:
    sys.stdout.write(summary_text)
sys.stdout.flush()
sys.exit(exit_code)
PY
}

finish() {
  write_meta
  emit_report
  exit $?
}

arg_error() {
  local msg="$1"
  printf 'showcase_btree: %s\n' "$msg" >&2
  printf '用 --help 查看用法。\n' >&2
  PRECHECK_ERROR="参数错误: $msg"
  prepare_output
  add_plan_row "precheck" "precheck_error" "-1" "0" "0" "" "" "$PRECHECK_ERROR"
  finish
}

precheck_fail() {
  PRECHECK_ERROR="$1"
  printf 'showcase_btree: 预检失败: %s\n' "$1" >&2
  add_plan_row "precheck" "precheck_error" "-1" "0" "0" "" "" "$1"
  finish
}

parse_args() {
  local v
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --ci)
        CI=1
        shift
        ;;
      --keep)
        KEEP=1
        shift
        ;;
      --base-port)
        [[ $# -ge 2 && -n "${2:-}" && "${2:-}" != -* ]] || arg_error "--base-port 需要一个参数"
        shift 2
        ;;
      --base-port=*)
        [[ -n "${1#*=}" ]] || arg_error "--base-port 需要一个参数"
        shift
        ;;
      --out)
        [[ $# -ge 2 && -n "${2:-}" && "${2:-}" != -* ]] || arg_error "--out 需要一个目录参数"
        resolve_out_dir "$2"
        shift 2
        ;;
      --out=*)
        [[ -n "${1#*=}" ]] || arg_error "--out 需要一个目录参数"
        resolve_out_dir "${1#*=}"
        shift
        ;;
      --deadline)
        [[ $# -ge 2 && -n "${2:-}" && "${2:-}" != -* ]] || arg_error "--deadline 需要一个秒数"
        validate_seconds "$2" 0 || arg_error "--deadline 需要正数秒，收到: $2"
        DEADLINE_MS="$(seconds_to_ms "$2")"
        shift 2
        ;;
      --deadline=*)
        v="${1#*=}"
        [[ -n "$v" ]] || arg_error "--deadline 需要一个秒数"
        validate_seconds "$v" 0 || arg_error "--deadline 需要正数秒，收到: $v"
        DEADLINE_MS="$(seconds_to_ms "$v")"
        shift
        ;;
      --timeout)
        [[ $# -ge 2 && -n "${2:-}" && "${2:-}" != -* ]] || arg_error "--timeout 需要一个秒数"
        validate_seconds "$2" 0 || arg_error "--timeout 需要正数秒，收到: $2"
        STEP_TIMEOUT_MS="$(seconds_to_ms "$2")"
        shift 2
        ;;
      --timeout=*)
        v="${1#*=}"
        [[ -n "$v" ]] || arg_error "--timeout 需要一个秒数"
        validate_seconds "$v" 0 || arg_error "--timeout 需要正数秒，收到: $v"
        STEP_TIMEOUT_MS="$(seconds_to_ms "$v")"
        shift
        ;;
      --pace)
        [[ $# -ge 2 && -n "${2:-}" && "${2:-}" != -* ]] || arg_error "--pace 需要一个秒数"
        validate_seconds "$2" 1 || arg_error "--pace 需要非负数秒，收到: $2"
        PACE_MS="$(seconds_to_ms "$2")"
        shift 2
        ;;
      --pace=*)
        v="${1#*=}"
        [[ -n "$v" ]] || arg_error "--pace 需要一个秒数"
        validate_seconds "$v" 1 || arg_error "--pace 需要非负数秒，收到: $v"
        PACE_MS="$(seconds_to_ms "$v")"
        shift
        ;;
      -h | --help)
        usage
        exit 0
        ;;
      *)
        arg_error "未知参数: $1"
        ;;
    esac
  done
  if [[ "$CI" -eq 1 ]]; then
    PACE_MS=0
  fi
  return 0
}

supports_modern_bench() {
  local bin="$1" help
  [[ -f "$bin" && -x "$bin" ]] || return 1
  help="$("$bin" --help 2>&1)" || return 1
  [[ "$help" == *"--concurrency-mode"* && "$help" == *"--json"* ]] || return 1
  return 0
}

find_bench_bin() {
  local build_bench="$BUILD_DIR/bin/bustub-btree-bench"
  local -a cands=()
  local f cand
  local -A seen=()
  [[ -n "${BTREE_BENCH_BIN:-}" ]] && cands+=("$BTREE_BENCH_BIN")
  cands+=(
    "$build_bench"
    "$ROOT/build-btree-tests/bin/bustub-btree-bench"
    "$ROOT/build/bin/bustub-btree-bench"
  )
  for f in "$ROOT"/build*/bin/bustub-btree-bench; do
    [[ -e "$f" ]] && cands+=("$f")
  done
  for cand in "${cands[@]}"; do
    [[ -n "$cand" ]] || continue
    [[ -n "${seen[$cand]:-}" ]] && continue
    seen[$cand]=1
    if supports_modern_bench "$cand"; then
      BENCH_BIN="$cand"
      BENCH_HELP_OK=1
      if [[ "$cand" == "$build_bench" ]]; then
        BENCH_FALLBACK=0
        BENCH_NOTE="基准二进制来自 BUILD_DIR：$build_bench"
      else
        BENCH_FALLBACK=1
        local why
        if [[ ! -e "$build_bench" ]]; then
          why="不存在"
        elif ! supports_modern_bench "$build_bench"; then
          why="存在但不支持 --concurrency-mode/--json（旧版仅支持 --duration）"
        else
          why="未被选中（BTREE_BENCH_BIN 优先）"
        fi
        BENCH_NOTE="BUILD_DIR 的基准二进制 $build_bench ${why}；已选用兼容构建目录的基准二进制：$cand"
      fi
      return 0
    fi
  done
  return 1
}

run_precheck() {
  local t0 key bin_var bin list elapsed
  t0=$(_now_ms)
  if ! command -v python3 >/dev/null 2>&1; then
    precheck_fail "缺少 python3（报告生成与基准 JSON 解析需要）"
  fi
  if [[ ! -d "$BUILD_DIR" ]]; then
    precheck_fail "构建目录不存在: $BUILD_DIR。请先构建（示例）：cmake --build \"$BUILD_DIR\" --target b_plus_tree_concurrency_model_test b_plus_tree_structural_conflict_test b_plus_tree_iterator_concurrent_test btree-bench"
  fi
  TEST_MODEL_BIN="$BUILD_DIR/test/b_plus_tree_concurrency_model_test"
  TEST_STRUCTURAL_BIN="$BUILD_DIR/test/b_plus_tree_structural_conflict_test"
  TEST_ITERATOR_BIN="$BUILD_DIR/test/b_plus_tree_iterator_concurrent_test"
  local missing=()
  [[ -x "$TEST_MODEL_BIN" ]] || missing+=("$TEST_MODEL_BIN")
  [[ -x "$TEST_STRUCTURAL_BIN" ]] || missing+=("$TEST_STRUCTURAL_BIN")
  [[ -x "$TEST_ITERATOR_BIN" ]] || missing+=("$TEST_ITERATOR_BIN")
  if [[ "${#missing[@]}" -gt 0 ]]; then
    precheck_fail "缺少或不可执行的并发测试二进制: ${missing[*]}。请构建：cmake --build \"$BUILD_DIR\" --target b_plus_tree_concurrency_model_test b_plus_tree_structural_conflict_test b_plus_tree_iterator_concurrent_test btree-bench"
  fi
  for key in model structural iterator; do
    bin_var="TEST_${key^^}_BIN"
    bin="${!bin_var}"
    list="$RAW_DIR/list_${key}.txt"
    if ! "$bin" --gtest_list_tests >"$list" 2>&1; then
      precheck_fail "无法列出 $key gtest 用例: $bin（日志 $list）"
    fi
    if ! grep -q '^  [^ ]' "$list"; then
      precheck_fail "$key gtest 未列出任何用例: $bin；请确认二进制与当前源码匹配并重新构建 $BUILD_DIR"
    fi
  done
  if ! find_bench_bin; then
    precheck_fail "找不到支持 --concurrency-mode/--json 的 bustub-btree-bench。请构建：cmake --build \"$BUILD_DIR\" --target btree-bench（若 $BUILD_DIR/bin/bustub-btree-bench 是旧版仅支持 --duration，需要重建该 target，或用 BUILD_DIR 指向兼容构建目录 / 设置 BTREE_BENCH_BIN）"
  fi
  elapsed=$(( $(_now_ms) - t0 ))
  add_plan_row "precheck" "precheck" "0" "$elapsed" "0" "" "" ""
  _out "[precheck] BUILD_DIR=$BUILD_DIR"
  _out "[precheck] gtest binaries: model / structural / iterator"
  _out "[precheck] bench=$BENCH_BIN"
  if [[ "$BENCH_FALLBACK" -eq 1 ]]; then
    _out "[precheck] 注意: $BENCH_NOTE"
  fi
}

run_gtest_step() { # <key> <step_name>
  local key="$1" name="$2"
  local bin_var="TEST_${key^^}_BIN"
  local bin="${!bin_var}"
  local log_rel="raw/test_${key}.log" aux_rel="raw/list_${key}.txt"
  local log="$OUT_DIR/$log_rel"
  local rem_ms=$(( DEADLINE_MS - ($(_now_ms) - START_MS) ))
  if [[ "$rem_ms" -le 0 ]]; then
    add_plan_row "$name" "gtest" "124" "0" "0" "$log_rel" "$aux_rel" "deadline_exceeded"
    _out "[step] $name: 跳过（--deadline 已耗尽）"
    return 0
  fi
  local limit_ms="$STEP_TIMEOUT_MS"
  [[ "$rem_ms" -lt "$limit_ms" ]] && limit_ms="$rem_ms"
  local limit_s
  limit_s="$(awk -v ms="$limit_ms" 'BEGIN { printf "%.3f", ms / 1000.0 }')"
  _out "[step] $name: $bin (profile=$PROFILE, concurrency=crabbing, limit=${limit_s}s)"
  local s e rc
  s=$(_now_ms)
  env BTREE_TEST_PROFILE="$PROFILE" BUSTUB_BTREE_CONCURRENCY_MODE=crabbing \
    timeout -k 5s "${limit_s}s" "$bin" --gtest_filter='*' --gtest_color=no \
    >"$log" 2>&1
  rc=$?
  e=$(_now_ms)
  add_plan_row "$name" "gtest" "$rc" "$((e - s))" "$limit_ms" "$log_rel" "$aux_rel" "$bin"
  _out "         rc=$rc wall_ms=$((e - s)) log=$log_rel"
}

run_bench_step() { # <mode>
  local mode="$1"
  local name="bench_${mode}"
  local json_rel="raw/bench_${mode}.json" log_rel="raw/bench_${mode}.log"
  local json="$OUT_DIR/$json_rel" log="$OUT_DIR/$log_rel"
  rm -f "$json" "$log"
  local rem_ms=$(( DEADLINE_MS - ($(_now_ms) - START_MS) ))
  if [[ "$rem_ms" -le 0 ]]; then
    add_plan_row "$name" "bench" "124" "0" "0" "$log_rel" "$json_rel" "$mode"
    _out "[step] $name: 跳过（--deadline 已耗尽）"
    return 0
  fi
  local limit_ms="$STEP_TIMEOUT_MS"
  [[ "$rem_ms" -lt "$limit_ms" ]] && limit_ms="$rem_ms"
  local limit_s
  limit_s="$(awk -v ms="$limit_ms" 'BEGIN { printf "%.3f", ms / 1000.0 }')"
  _out "[step] $name: $BENCH_BIN --concurrency-mode $mode (limit=${limit_s}s)"
  local s e rc
  s=$(_now_ms)
  env -u BUSTUB_BTREE_CONCURRENCY_MODE timeout -k 5s "${limit_s}s" "$BENCH_BIN" \
    --duration-ms "$BENCH_DURATION_MS" --warmup-ms "$BENCH_WARMUP_MS" --repeats "$BENCH_REPEATS" \
    --keys "$BENCH_KEYS" --bpm-size "$BENCH_BPM_SIZE" --seed "$BENCH_SEED" \
    --workload "$BENCH_WORKLOAD" --distribution "$BENCH_DISTRIBUTION" --tombstones "$BENCH_TOMBSTONES" \
    --threads "$BENCH_THREADS" --scan-length "$BENCH_SCAN_LENGTH" \
    --concurrency-mode "$mode" --json "$json" >"$log" 2>&1
  rc=$?
  e=$(_now_ms)
  add_plan_row "$name" "bench" "$rc" "$((e - s))" "$limit_ms" "$log_rel" "$json_rel" "$mode"
  _out "         rc=$rc wall_ms=$((e - s)) json=$json_rel"
}

pace_sleep() {
  [[ "$CI" -eq 1 || "$PACE_MS" -le 0 ]] && return 0
  local rem_ms=$(( DEADLINE_MS - ($(_now_ms) - START_MS) ))
  [[ "$rem_ms" -le 0 ]] && return 0
  local ms="$PACE_MS" s
  [[ "$rem_ms" -lt "$ms" ]] && ms="$rem_ms"
  s="$(awk -v ms="$ms" 'BEGIN { printf "%.3f", ms / 1000.0 }')"
  sleep "$s" || true
}

main() {
  prescan_args "$@"
  if [[ "$HELP_REQUESTED" -eq 1 ]]; then
    usage
    exit 0
  fi
  CI="$CI_HINT"
  START_MS=$(_now_ms)
  resolve_out_dir "$OUT_HINT"
  parse_args "$@"
  if [[ "$CI" -eq 1 ]]; then
    PACE_MS=0
  fi

  local build_input="${BUILD_DIR_INPUT:-}"
  if [[ -z "$build_input" ]]; then
    BUILD_DIR="$ROOT/build-linux"
  elif [[ "$build_input" = /* ]]; then
    BUILD_DIR="$build_input"
  else
    BUILD_DIR="$ROOT/$build_input"
  fi
  TEST_MODEL_BIN="$BUILD_DIR/test/b_plus_tree_concurrency_model_test"
  TEST_STRUCTURAL_BIN="$BUILD_DIR/test/b_plus_tree_structural_conflict_test"
  TEST_ITERATOR_BIN="$BUILD_DIR/test/b_plus_tree_iterator_concurrent_test"

  prepare_output
  run_precheck
  pace_sleep
  run_gtest_step model "gtest_model"
  pace_sleep
  run_gtest_step structural "gtest_structural"
  pace_sleep
  run_gtest_step iterator "gtest_iterator"
  pace_sleep
  run_bench_step global
  pace_sleep
  run_bench_step crabbing
  add_plan_row "bench_compare" "compare" "0" "0" "0" "" "" ""
  finish
}

main "$@"
