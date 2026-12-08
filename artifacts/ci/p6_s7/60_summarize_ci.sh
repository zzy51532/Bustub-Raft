#!/usr/bin/env bash
# P6 S7: summarize Linux full CI (16 phases / 50 targets) from logs into TSVs.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
ART=$ROOT/artifacts/ci/p6_s7
LOGS=$ART/wsl_tmp_logs
CI=$ART/linux_full_ci.log
cd "$ART" || exit 1

echo "== CI tail =="
tail -20 "$CI" | sed 's/^/  /'

echo
echo "== phase results (from '== phase ==' headers + CI summary block) =="
python3 - "$CI" "$ART/ci_phases.tsv" <<'PY'
import sys
from pathlib import Path
ci, out = Path(sys.argv[1]), Path(sys.argv[2])
lines = ci.read_text(encoding="utf-8", errors="replace").splitlines()
phases = []
current = None
for line in lines:
    s = line.strip()
    if s.startswith("== ") and s.endswith(" ==") and len(s) > 6:
        current = s[3:-3].strip()
        phases.append([current, "ran", ""])
    elif current and s in ("RESULT: PASS", "RESULT: FAILED"):
        if s == "RESULT: PASS":
            for p in reversed(phases):
                if p[1] == "ran":
                    p[1] = "PASS"
                    break
        else:
            for p in reversed(phases):
                if p[1] == "ran":
                    p[1] = "FAILED"
                    break
    elif current and ("FAILED" in s and s.startswith("FAILED")):
        for p in reversed(phases):
            if p[1] == "ran":
                p[1] = "FAILED"
                break
# summary block overrides: key = phase label
summary = {}
in_summary = False
for line in lines:
    if line.strip() == "===== CI summary =====":
        in_summary = True
        continue
    if in_summary and line.strip():
        m = line.rstrip()
        # fixed-width: label padded to 22 chars, then value
        label, value = m[:22].strip(), m[22:].strip()
        summary[label] = value
merged = []
seen = set()
for name, status, _ in phases:
    if name in summary:
        mixed = summary[name]
        status = "PASS" if mixed.startswith("ok") else "FAILED"
        merged.append((name, status, mixed))
        seen.add(name)
    else:
        merged.append((name, status, "no CI-summary row"))
for name, value in summary.items():
    if name not in seen:
        merged.append((name, "PASS" if value.startswith("ok") else "FAILED", value))
with out.open("w", encoding="utf-8") as fh:
    fh.write("phase\tresult\tdetail\n")
    for row in merged:
        fh.write("\t".join(row) + "\n")
print(f"phases={len(merged)}")
for row in merged:
    print(f"  {row[0]:<24} {row[1]:<7} {row[2]}")
PY

echo
echo "== per-target test counts (base/asan/tsan/ubsan) =="
for mode in base asan tsan ubsan; do
  tsv="$ART/${mode}_per_target.tsv"
  printf 'target\ttests\tfailed\tskipped\trc\n' >"$tsv"
  total=0; tfail=0; tskip=0; bad=0
  while IFS= read -r t; do
    [ -z "$t" ] && continue
    f="$LOGS/ci_${mode}_${t}.log"
    if [ ! -f "$f" ]; then
      printf '%s\tMISSING\t0\t0\tNA\n' "$t" >>"$tsv"; bad=$((bad+1)); continue
    fi
    ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$f" | grep -oE '[0-9]+' | tail -1)
    pass=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$f" | grep -oE '[0-9]+' | tail -1)
    failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$f" | grep -oE '[0-9]+' | tail -1)
    skip=$(grep -oE '^\[  SKIPPED \] [0-9]+ tests?' "$f" | grep -oE '[0-9]+' | tail -1)
    [ -z "${ran:-}" ] && ran=0; [ -z "${failed:-}" ] && failed=0; [ -z "${skip:-}" ] && skip=0
    printf '%s\t%s\t%s\t%s\trc0\n' "$t" "$ran" "$failed" "$skip" >>"$tsv"
    total=$((total + ran)); tfail=$((tfail + failed)); tskip=$((tskip + skip))
  done <"$ART/ci_targets_50.txt"
  echo "  ${mode}: targets=$(wc -l < "$tsv" | awk '{print $1-1}') cases=$total failed=$tfail skipped=$tskip missing_or_bad=$bad"
done

echo
echo "== sanitizer anomaly grep =="
for mode in asan tsan ubsan; do
  case "$mode" in
    asan) pat="ERROR: (Address|Leak)Sanitizer" ;;
    tsan) pat="WARNING: ThreadSanitizer" ;;
    ubsan) pat="runtime error:" ;;
  esac
  n=$(grep -lE "$pat" "$LOGS"/ci_${mode}_*.log 2>/dev/null | wc -l)
  echo "  ${mode}_logs_with_anomaly=$n"
done

echo
echo "== valgrind =="
if [ -f "$LOGS/ci_valgrind.log" ]; then
  grep -E "ERROR SUMMARY|All heap blocks were freed|definitely lost|indirectly lost" "$LOGS/ci_valgrind.log" | head -6 | sed 's/^/  /'
else
  echo "  missing ci_valgrind.log"
fi

echo
echo "== coverage =="
grep -E "^===|lines\.|functions\.|branches\." "$CI" | tail -8 | sed 's/^/  /'
[ -f "$ART/coverage_summary.txt" ] && cat "$ART/coverage_summary.txt" | sed 's/^/  /'
