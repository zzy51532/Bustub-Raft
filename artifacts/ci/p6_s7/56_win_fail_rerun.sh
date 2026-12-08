#!/usr/bin/env bash
# P6 S7 follow-up: classify Windows failing targets (deterministic vs flake) with 2 extra rounds.
set -u
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/ci/p6_s7"
OUT="$ART/windows_tests_rerun"
rm -rf "$OUT"; mkdir -p "$OUT"
cd "$ROOT" || exit 1
TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/p6_s7_win_rerun"
TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/p6_s7_win_rerun"
rm -rf "$TEMP_MSYS_BASE"; mkdir -p "$TEMP_MSYS_BASE"

# failing targets from the main run (rc != 0 or failed > 0)
mapfile -t BAD < <(awk -F'\t' 'NR>1 && ($2!=0 || $6!=0) {print $1}' "$ART/windows_tests/summary.tsv" | sed 's/\r$//')
echo "failing_targets=${BAD[*]:-none}" | tee "$OUT/console.log"
if [ "${#BAD[@]}" -eq 0 ]; then echo "no failures to rerun" | tee -a "$OUT/console.log"; exit 0; fi

for r in 2 3; do
  for t in "${BAD[@]}"; do
    [ -z "$t" ] && continue
    log="$OUT/r${r}_${t}.log"
    mkdir -p "$TEMP_MSYS_BASE/$t$r"
    start=$(date +%s)
    TEMP="$TEMP_WIN_BASE/$t$r" TMP="$TEMP_WIN_BASE/$t$r" TMPDIR="" \
      timeout 240 "./build/test/$t.exe" --gtest_brief=1 >"$log" 2>&1 </dev/null
    rc=$?
    dur=$(( $(date +%s) - start ))
    failures=$(grep -E '^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$log" | sed -E 's/^\[  FAILED  \] //' | tr '\n' ';')
    passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
    echo "round=$r $t rc=$rc ${dur}s passed=${passed:-0} failures=[${failures:-}]" | tee -a "$OUT/console.log"
  done
done
