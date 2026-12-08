#!/usr/bin/env bash
# T02: repeat full CI twice for stability/flake evidence (warm caches).
# Copies /tmp evidence to Windows %TEMP% after each run (WSL /tmp is volatile).
set -uo pipefail
cd /home/administrator/bustub || exit 3
BASE=/mnt/c/Users/Administrator/AppData/Local/Temp/phase4_t02

for n in 5 6; do
  OUT="$BASE/run$n"
  mkdir -p "$OUT/tmp_logs"
  rm -f "$OUT"/*.log "$OUT"/*.txt "$OUT"/*.info 2>/dev/null
  rm -f "$OUT/tmp_logs"/*.log 2>/dev/null
  LOG="/tmp/t02_ci_full_run$n.log"
  EXITF="/tmp/t02_ci_full_run$n.exit"
  rm -f "$LOG" "$EXITF"

  {
    echo "===== T02 FULL CI RUN$n ====="
    echo "START: $(date '+%Y-%m-%d %H:%M:%S %z')"
    echo "HOST:  $(uname -a)"
    echo "======================="
  } > "$LOG"

  timeout --signal=TERM --kill-after=120 7200 bash scripts/linux/ci.sh >> "$LOG" 2>&1
  rc=$?
  {
    echo "===== T02 FULL CI RUN$n END ====="
    echo "END: $(date '+%Y-%m-%d %H:%M:%S %z')"
    echo "RC: $rc"
  } >> "$LOG"
  echo "$rc" > "$EXITF"

  # copy-out immediately
  cp "$LOG" "$OUT/ci_full_stdout.log" 2>/dev/null
  for f in /tmp/ci_build_build-linux.log /tmp/ci_build_build-asan.log /tmp/ci_build_build-tsan.log \
           /tmp/ci_build_build-ubsan.log /tmp/ci_build_build-cov.log; do
    cp "$f" "$OUT/" 2>/dev/null
  done
  cp /tmp/ci_p4.log /tmp/ci_p5.log /tmp/ci_backup.log /tmp/ci_stress.log /tmp/ci_valgrind.log /tmp/ci_valgrind_run.log "$OUT/" 2>/dev/null
  cp /tmp/ci_cov_repl.info /tmp/ci_cov.info "$OUT/" 2>/dev/null
  cp /tmp/ci_*.log "$OUT/tmp_logs/" 2>/dev/null

  # analysis
  {
    echo "===== RUN$n STAGE HEADERS ====="
    grep -E '^== ' "$LOG"
    echo
    echo "===== RUN$n SUMMARY ====="
    sed -n '/===== CI summary =====/,$p' "$LOG"
    echo
    echo "===== RUN$n FAILED LINES ====="
    { grep -E '^\s+FAILED:' "$LOG" || echo "(none)"; }
    echo
    echo "===== RUN$n ASAN SANITIZER MATCHES ====="
    { grep -lE 'ERROR: (Address|Leak|Thread|Memory)Sanitizer' /tmp/ci_asan_*.log 2>/dev/null || echo "(none)"; }
    echo
    echo "===== RUN$n TSAN WARNINGS ====="
    { grep -l 'WARNING: ThreadSanitizer' /tmp/ci_tsan_*.log 2>/dev/null || echo "(none)"; }
    echo
    echo "===== RUN$n UBSAN ERRORS ====="
    { grep -l 'runtime error:' /tmp/ci_ubsan_*.log 2>/dev/null || echo "(none)"; }
    echo
    echo "===== RUN$n COVERAGE ====="
    { grep -E 'lines\.\.|functions\.\.' "$LOG" | tail -3; }
  } > "$OUT/analysis.txt" 2>&1

  echo "RUN${n}_DONE rc=$rc"
done
echo "ALL_REPEATS_DONE"
