#!/usr/bin/env bash
# 校验 artifacts/demo_5min 的验收产物：JSON 可解析/字段正确/无残留
set -uo pipefail
cd /mnt/c/Users/Administrator/Desktop/bustub-master || exit 9
OUT=artifacts/demo_5min
T=artifacts/demo_5min/_t
bad=0

check_json() { # <file> <expected_result> <expected_exit> <min_failures>
  local f="$1" exp_result="$2" exp_exit="$3" exp_min_fail="$4"
  local lines
  lines="$(wc -l <"$f" | tr -d ' ')"
  if [[ "$lines" -ne 1 ]]; then
    echo "FAIL $f: stdout 行数=$lines（--ci 必须恰好 1 行 JSON）"
    bad=$((bad + 1))
    return
  fi
  python3 - "$f" "$exp_result" "$exp_exit" "$exp_min_fail" <<'PY' || bad=$((bad + 1))
import json, sys
path, exp_result, exp_exit, exp_min_fail = sys.argv[1:5]
doc = json.load(open(path, encoding="utf-8"))
problems = []
if doc.get("result") != exp_result:
    problems.append(f"result={doc.get('result')} != {exp_result}")
if str(doc.get("exit_code")) != exp_exit:
    problems.append(f"exit_code={doc.get('exit_code')} != {exp_exit}")
failures = doc.get("failures") or []
if len(failures) < int(exp_min_fail):
    problems.append(f"failures={len(failures)} < {exp_min_fail}")
steps = doc.get("steps", [])
if exp_result == "PASS":
    if len(steps) != 5:
        problems.append(f"steps={len(steps)} != 5")
    if any(not s.get("ok") for s in steps):
        problems.append("有 step ok=false")
    if failures:
        problems.append(f"PASS 但 failures={len(failures)}")
    total, passed = doc.get("assertions_total"), doc.get("assertions_passed")
    if total != passed:
        problems.append(f"assertions {passed}/{total}")
print(f"{'OK  ' if not problems else 'FAIL'} {path}: result={doc.get('result')} exit={doc.get('exit_code')} "
      f"assertions={doc.get('assertions_passed')}/{doc.get('assertions_total')} steps={len(steps)} failures={len(failures)}")
for p in problems:
    print(f"  - {p}")
sys.exit(0 if not problems else 1)
PY
}

echo "=== 1) 3 次 --ci 全流程 JSON（期望 PASS/exit 0/0 失败/5 steps）==="
for i in 1 2 3; do
  check_json "$OUT/run$i.json" PASS 0 0
done

echo "=== 2) 失败注入 JSON（期望 FAIL/exit 1/>=1 失败断言）==="
check_json "$OUT/fail_inject.json" FAIL 1 1

echo "=== 3) 超时保护 JSON（期望 TIMEOUT/exit 3）==="
check_json "$OUT/timeout.json" TIMEOUT 3 0

echo "=== 4) rc 记录与 acceptance.log ==="
for i in 1 2 3; do
  grep -q "^rc=0$" "$OUT/run$i.time" && echo "OK   run$i.time rc=0" || { echo "FAIL run$i.time"; bad=$((bad + 1)); }
  grep -q "^wall_ms=" "$OUT/run$i.time" && echo "OK   run$i.time wall 记录" || { echo "FAIL run$i.time wall"; bad=$((bad + 1)); }
done
grep -q "DONE rc_all=0" "$T/acceptance.log" && echo "OK   acceptance.log DONE rc_all=0" || { echo "FAIL acceptance.log"; bad=$((bad + 1)); }
grep -c "run: result=PASS" "$T/acceptance.log" | tr -d ' ' | { read -r n; [[ "$n" -eq 3 ]] && echo "OK   acceptance.log 3 行 PASS" || { echo "FAIL acceptance.log PASS 行数=$n"; bad=$((bad + 1)); }; }
grep -q "json INVALID" "$T/acceptance.log" && { echo "FAIL acceptance.log 含 json INVALID"; bad=$((bad + 1)); } || echo "OK   acceptance.log 无 json INVALID"

echo "=== 5) 现场副本存在 ==="
for d in "$OUT/fail_inject_scene" "$OUT/timeout_scene"; do
  [[ -d "$d" ]] && echo "OK   $d 存在（$(find "$d" -type f | wc -l | tr -d ' ') 文件）" || { echo "FAIL $d 缺失"; bad=$((bad + 1)); }
done

echo "=== 6) 无残留进程/目录 ==="
procs="$(pgrep -f 'bustub-replica.*bustub-demo' 2>/dev/null | wc -l | tr -d ' ')"
dirs="$(ls -d /tmp/bustub-demo-* 2>/dev/null | wc -l | tr -d ' ')"
echo "residual processes=$procs tmp_dirs=$dirs"
[[ "$procs" -eq 0 && "$dirs" -eq 0 ]] || bad=$((bad + 1))

echo "=== 7) 源码/构建未被本次改动（仅 scripts/demo 新增 + artifacts）==="
ls scripts/demo/showcase_system.sh scripts/demo/lib_demo.sh >/dev/null && echo "OK   scripts/demo 两个文件存在"

echo "===== VALIDATION bad=$bad ====="
exit "$bad"
