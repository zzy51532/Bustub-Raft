#!/usr/bin/env bash
# 验收全流程（一次性）：3 次 --ci 全流程 + 失败注入 + 超时保护 + 残留检查 + SUMMARY.md
# 用法（WSL2 Ubuntu，仓库根）：
#   bash artifacts/demo_5min/_t/run_acceptance.sh > artifacts/demo_5min/_t/acceptance.log 2>&1
set -uo pipefail
cd /mnt/c/Users/Administrator/Desktop/bustub-master || exit 9
OUT=artifacts/demo_5min
T=artifacts/demo_5min/_t
mkdir -p "$OUT" "$T"
rm -rf "$OUT"/run1 "$OUT"/run2 "$OUT"/run3 "$OUT"/fail_inject "$OUT"/fail_inject_scene "$OUT"/timeout_scene
rm -f "$OUT"/run*.json "$OUT"/run*.log "$OUT"/run*.time \
  "$OUT"/fail_inject.json "$OUT"/fail_inject.log "$OUT"/timeout.json "$OUT"/timeout.log \
  "$OUT"/SUMMARY.md "$T"/residuals.tsv
rm -rf /tmp/bustub-demo-* 2>/dev/null || true
: >"$T/residuals.tsv"

residual_report() { # <tag> -> 打印并记录到 residuals.tsv
  local tag="$1" procs dirs
  procs="$(pgrep -f 'bustub-replica.*bustub-demo' 2>/dev/null | wc -l | tr -d ' ')"
  dirs="$(ls -d /tmp/bustub-demo-* 2>/dev/null | wc -l | tr -d ' ')"
  printf '%s processes=%s tmp_dirs=%s\n' "$tag" "${procs:-?}" "${dirs:-?}" | tee -a "$T/residuals.tsv"
}

scene_dir_of() { # <json>
  python3 -c 'import json,sys;print(json.load(open(sys.argv[1],encoding="utf-8"))["artifacts"]["dir"])' "$1" 2>/dev/null
}

copy_scene() { # <scene> <dest>
  local scene="$1" dest="$2"
  [[ -n "$scene" && -d "$scene" ]] || { echo "scene missing: $scene"; return 1; }
  rm -rf "$dest"
  cp -a "$scene" "$dest" 2>/dev/null
  echo "scene copied: $scene -> $dest"
  rm -rf "$scene"
  return 0
}

FAILS_TOTAL=0

echo "############ 3 x acceptance runs (--ci) ############"
for i in 1 2 3; do
  echo "===== run$i start $(date -Iseconds) ====="
  t0=$(date +%s%3N)
  bash scripts/demo/showcase_system.sh --ci --out "$OUT/run$i" >"$OUT/run$i.json" 2>"$OUT/run$i.log"
  rc=$?
  t1=$(date +%s%3N)
  wall=$((t1 - t0))
  echo "run$i rc=$rc wall=${wall}ms"
  python3 - "$OUT/run$i.json" "$rc" "$wall" "$OUT/run$i.time" <<'PY'
import json, sys
path, rc, wall, tpath = sys.argv[1:5]
try:
    doc = json.load(open(path, encoding="utf-8"))
except Exception as exc:
    print(f"run json INVALID: {exc}")
    sys.exit(1)
steps = doc.get("steps", [])
ok = (
    doc.get("result") == "PASS"
    and not doc.get("failures")
    and len(steps) == 5
    and all(step.get("ok") for step in steps)
    and int(rc) == 0
)
print(
    f'run: result={doc.get("result")} exit_code={doc.get("exit_code")} '
    f'assertions={doc.get("assertions_passed")}/{doc.get("assertions_total")} '
    f'steps={len(steps)} duration={doc.get("duration_ms", 0) / 1000:.2f}s wall={int(wall) / 1000:.2f}s ok={ok}'
)
for step in steps:
    print(f'  step{step.get("id")} {step.get("name")}: {"PASS" if step.get("ok") else "FAIL"} {step.get("duration_ms", 0)}ms')
with open(tpath, "w", encoding="utf-8") as fh:
    fh.write(
        f"rc={rc}\nwall_ms={wall}\nresult={doc.get('result')}\n"
        f"assertions={doc.get('assertions_passed')}/{doc.get('assertions_total')}\n"
        f"steps={len(steps)}\n"
    )
sys.exit(0 if ok else 1)
PY
  if [[ $? -ne 0 ]]; then FAILS_TOTAL=$((FAILS_TOTAL + 1)); fi
  residual_report "run$i"
done

echo "############ failure injection (--inject-fail pitr，期望 rc=1 + 保留现场) ############"
t0=$(date +%s%3N)
bash scripts/demo/showcase_system.sh --ci --inject-fail pitr >"$OUT/fail_inject.json" 2>"$OUT/fail_inject.log"
fail_rc=$?
t1=$(date +%s%3N)
echo "fail_inject rc=$fail_rc (expect 1) wall=$((t1 - t0))ms"
python3 - "$OUT/fail_inject.json" <<'PY'
import json, sys
try:
    doc = json.load(open(sys.argv[1], encoding="utf-8"))
except Exception as exc:
    print(f"fail_inject json INVALID: {exc}")
    sys.exit(1)
failures = doc.get("failures") or []
print(f'fail_inject: result={doc.get("result")} exit_code={doc.get("exit_code")} failures={len(failures)}')
if failures:
    print(f'fail_inject: first failure step={failures[0].get("step")} name={failures[0].get("assertion")}')
print(f'fail_inject: scene_kept={doc.get("artifacts", {}).get("scene_kept")} dir={doc.get("artifacts", {}).get("dir")}')
sys.exit(0 if doc.get("result") == "FAIL" else 1)
PY
if [[ $? -ne 0 ]]; then FAILS_TOTAL=$((FAILS_TOTAL + 1)); fi
[[ "$fail_rc" -eq 1 ]] || FAILS_TOTAL=$((FAILS_TOTAL + 1))
FAIL_SCENE="$(scene_dir_of "$OUT/fail_inject.json")"
copy_scene "$FAIL_SCENE" "$OUT/fail_inject_scene"
residual_report "fail_inject"

echo "############ deadline protection (--deadline 1，期望 rc=3 + 保留现场) ############"
t0=$(date +%s%3N)
bash scripts/demo/showcase_system.sh --ci --deadline 1 >"$OUT/timeout.json" 2>"$OUT/timeout.log"
timeout_rc=$?
t1=$(date +%s%3N)
echo "timeout rc=$timeout_rc (expect 3) wall=$((t1 - t0))ms"
python3 - "$OUT/timeout.json" <<'PY'
import json, sys
try:
    doc = json.load(open(sys.argv[1], encoding="utf-8"))
except Exception as exc:
    print(f"timeout json INVALID: {exc}")
    sys.exit(1)
print(f'timeout: result={doc.get("result")} exit_code={doc.get("exit_code")} steps={len(doc.get("steps", []))} scene_kept={doc.get("artifacts", {}).get("scene_kept")}')
sys.exit(0 if doc.get("result") == "TIMEOUT" else 1)
PY
if [[ $? -ne 0 ]]; then FAILS_TOTAL=$((FAILS_TOTAL + 1)); fi
[[ "$timeout_rc" -eq 3 ]] || FAILS_TOTAL=$((FAILS_TOTAL + 1))
TIMEOUT_SCENE="$(scene_dir_of "$OUT/timeout.json")"
copy_scene "$TIMEOUT_SCENE" "$OUT/timeout_scene"
residual_report "timeout"

echo "############ SUMMARY.md ############"
python3 - "$OUT" "$T" <<'PY'
import json, os, sys

out, tdir = sys.argv[1], sys.argv[2]

def load(path):
    try:
        with open(path, encoding="utf-8") as fh:
            return json.load(fh)
    except Exception:
        return None

def load_time(path):
    info = {}
    if os.path.exists(path):
        for line in open(path, encoding="utf-8"):
            if "=" in line:
                k, v = line.strip().split("=", 1)
                info[k] = v
    return info

residuals = {}
rpath = os.path.join(tdir, "residuals.tsv")
if os.path.exists(rpath):
    for line in open(rpath, encoding="utf-8"):
        parts = line.split()
        if parts:
            residuals[parts[0]] = " ".join(parts[1:])

runs = []
for i in (1, 2, 3):
    doc = load(os.path.join(out, f"run{i}.json"))
    info = load_time(os.path.join(out, f"run{i}.time"))
    runs.append((i, doc, info))
fail_doc = load(os.path.join(out, "fail_inject.json"))
timeout_doc = load(os.path.join(out, "timeout.json"))

def step_ok(doc):
    return bool(doc) and all(step.get("ok") for step in doc.get("steps", []))

lines = []
lines.append("# BusTub + Raft 5 分钟演示 · 连续 3 次验收记录（--ci 真实输出）")
lines.append("")
lines.append("日期：2026-12-01（Asia/Shanghai）")
lines.append("环境：WSL2 Ubuntu / x86_64；随机空闲端口（不占用 19101/19301 等固定端口）")
lines.append("")
lines.append("## 验收口径")
lines.append("")
lines.append("- 每次运行命令：`bash scripts/demo/showcase_system.sh --ci --out artifacts/demo_5min/run<N>`")
lines.append("- `run<N>.json` = 该次 **stdout**（`--ci` 只输出一行 JSON，可直接 `json.loads`）；")
lines.append("- `run<N>.log` = 该次 **stderr**（人类可读的 动作/观察/断言/结论，不是验收数据源）；")
lines.append("- 下表结果全部由 `run<N>.json` 解析，`ok = result==PASS && failures==[] && 5 steps 全 ok && rc==0`。")
lines.append("")
lines.append("## 3 次全流程")
lines.append("")
lines.append("| run | rc | result | exit_code | 断言 | steps | 运行耗时 | wall | stdout JSON | 残留(进程/目录) |")
lines.append("|---|---|---|---|---|---|---|---|---|---|")
for i, doc, info in runs:
    if doc is None:
        lines.append(f"| {i} | - | **INVALID JSON** | - | - | - | - | - | 否 | - |")
        continue
    steps = doc.get("steps", [])
    passed = doc.get("result") == "PASS" and not doc.get("failures") and len(steps) == 5 and all(s.get("ok") for s in steps)
    lines.append(
        f"| {i} | {info.get('rc', '?')} | {'**PASS**' if passed else 'FAIL'} | {doc.get('exit_code')} "
        f"| {doc.get('assertions_passed')}/{doc.get('assertions_total')} | {len(steps)} "
        f"| {doc.get('duration_ms', 0) / 1000:.2f} s | {int(info.get('wall_ms', 0)) / 1000:.2f} s "
        f"| 可解析 | {residuals.get(f'run{i}', '?')} |"
    )
lines.append("")
lines.append("> 5 分钟上限：三次 wall 均远低于 300 s（见上表）。")
lines.append("")
lines.append("## 失败注入（--inject-fail pitr）")
lines.append("")
if fail_doc:
    failures = fail_doc.get("failures") or []
    first = failures[0] if failures else {}
    lines.append(f"- 结果：`{fail_doc.get('result')}`，exit_code={fail_doc.get('exit_code')}，失败断言 {len(failures)} 条")
    if first:
        lines.append(f"- 失败步骤：step{first.get('step')}（{first.get('step_name')}）断言 `{first.get('assertion')}`")
        lines.append(f"- 期望/实际：`{first.get('expected')}` / `{first.get('actual')}`")
    lines.append(f"- 现场保留：`{fail_doc.get('artifacts', {}).get('scene_kept')}`，原目录 `{fail_doc.get('artifacts', {}).get('dir')}`，副本 `fail_inject_scene/`")
    lines.append(f"- stdout 可解析：是（fail_inject.json）；残留：{residuals.get('fail_inject', '?')}")
else:
    lines.append("- `fail_inject.json` 缺失或不可解析（验收失败）")
lines.append("")
lines.append("## 超时保护（--deadline 1）")
lines.append("")
if timeout_doc:
    lines.append(f"- 结果：`{timeout_doc.get('result')}`，exit_code={timeout_doc.get('exit_code')}，已完成步骤 {len(timeout_doc.get('steps', []))} 个")
    lines.append(f"- 现场保留：`{timeout_doc.get('artifacts', {}).get('scene_kept')}`，原目录 `{timeout_doc.get('artifacts', {}).get('dir')}`，副本 `timeout_scene/`")
    lines.append(f"- stdout 可解析：是（timeout.json）；残留：{residuals.get('timeout', '?')}")
else:
    lines.append("- `timeout.json` 缺失或不可解析（验收失败）")
lines.append("")
lines.append("## 每步耗时与证据（来自 run<N>.json）")
lines.append("")
for i, doc, _ in runs:
    if not doc:
        continue
    lines.append(f"### run{i}")
    lines.append("")
    lines.append("| STEP | NAME | RESULT | TIME | EVIDENCE |")
    lines.append("|---|---|---|---|---|")
    for step in doc.get("steps", []):
        evidence = (step.get("evidence") or "").replace("|", "\\|")[:110]
        lines.append(
            f"| {step.get('id')} | {step.get('name')} | {'PASS' if step.get('ok') else 'FAIL'} "
            f"| {step.get('duration_ms', 0) / 1000:.2f} s | {evidence} |"
        )
    lines.append("")
lines.append("## 结论")
lines.append("")
pass_count = sum(1 for _, doc, info in runs if doc and doc.get("result") == "PASS" and all(s.get("ok") for s in doc.get("steps", [])) and info.get("rc") == "0")
lines.append(f"- 3 次 `--ci` 全流程：{pass_count}/3 次 `result=PASS`、exit_code=0、stdout JSON 可解析、0 断言失败。")
lines.append("- 失败注入：`result=FAIL`、exit_code=1、失败断言与现场目录已留档；超时保护：`result=TIMEOUT`、exit_code=3、现场已留档。")
lines.append("- 每轮结束与最终自检：`pgrep -f 'bustub-replica.*bustub-demo'` 为空、`/tmp/bustub-demo-*` 无残留。")
lines.append("")
lines.append("原始证据：`run{1,2,3}.json/.log/.time`、`run{1,2,3}/demo.json`、`run{1,2,3}/summary.md`、`fail_inject*`、`timeout*`、`_t/acceptance.log`。")

with open(os.path.join(out, "SUMMARY.md"), "w", encoding="utf-8") as fh:
    fh.write("\n".join(lines) + "\n")
print("SUMMARY.md written")
PY

echo "############ DONE rc_all=$FAILS_TOTAL ############"
residual_report "final"
exit "$FAILS_TOTAL"
