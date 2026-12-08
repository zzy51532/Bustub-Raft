#!/usr/bin/env bash
# 额外回归：Linux 侧 T-LK-06 预算由 3000 收紧到 2000ms，需确认在 CI 的 ASan/TSan/UBSan 构建下不引入 flake。
# 只重建 s4_lifecycle_regression_test 的 1 个 TU + 链接；T12/T-LK-06 各跑 3 轮，记录耗时与结果。
set -uo pipefail
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
OUT="$ROOT/artifacts/ci/p5_s7_testfix/wsl_sanitizers"
rm -rf "$OUT"
mkdir -p "$OUT"
cd "$ROOT" || exit 1
FILTER='S4B01LifecycleRegressionTest.T12LifecycleIdempotentAndRestartRejected:S4B01LifecycleRegressionTest.Tlk06ShutdownFromWorkerThreadRejected'
: >"$OUT/console.log"
printf 'config\tround\trc\tsec\tpass_line\n' >"$OUT/summary.tsv"

for cfg in asan tsan ubsan; do
  bstart=$(date +%s)
  ninja -C "build-$cfg" s4_lifecycle_regression_test >"$OUT/${cfg}_build.log" 2>&1
  brc=$?
  bsec=$(( $(date +%s) - bstart ))
  wcount=$(grep -ciE 'warning:' "$OUT/${cfg}_build.log" || true)
  echo "build cfg=$cfg rc=$brc sec=$bsec warnings=$wcount" | tee -a "$OUT/console.log"
  [ "$brc" != "0" ] && { tail -20 "$OUT/${cfg}_build.log" | tee -a "$OUT/console.log"; continue; }
  for r in 1 2 3; do
    log="$OUT/${cfg}_r${r}.log"
    tdir="/tmp/p5_testfix_san/${cfg}${r}"
    rm -rf "$tdir"; mkdir -p "$tdir"
    start=$(date +%s)
    case "$cfg" in
      asan) TMPDIR="$tdir" ASAN_OPTIONS=detect_leaks=1 timeout 240 "./build-asan/test/s4_lifecycle_regression_test" --gtest_filter="$FILTER" --gtest_brief=1 >"$log" 2>&1 </dev/null ;;
      tsan) TMPDIR="$tdir" TSAN_OPTIONS=halt_on_error=0 timeout 240 "./build-tsan/test/s4_lifecycle_regression_test" --gtest_filter="$FILTER" --gtest_brief=1 >"$log" 2>&1 </dev/null ;;
      ubsan) TMPDIR="$tdir" timeout 240 "./build-ubsan/test/s4_lifecycle_regression_test" --gtest_filter="$FILTER" --gtest_brief=1 >"$log" 2>&1 </dev/null ;;
    esac
    rc=$?
    sec=$(( $(date +%s) - start ))
    pass_line=$(grep -E '^\[  PASSED  \]' "$log" | tail -1)
    [ -z "${pass_line:-}" ] && pass_line="(no PASSED line)"
    san_err=0
    grep -qE 'AddressSanitizer|LeakSanitizer|ThreadSanitizer|runtime error:' "$log" && san_err=1
    printf '%s\t%s\t%s\t%s\t%s\n' "$cfg" "$r" "$rc" "$sec" "$pass_line" >>"$OUT/summary.tsv"
    echo "cfg=$cfg round=$r rc=$rc sec=${sec}s sanitizer_err=$san_err $pass_line" | tee -a "$OUT/console.log"
    if [ "$rc" != "0" ] || [ "$san_err" != "0" ]; then
      { echo "===== ${cfg}_r${r} (rc=$rc sanitizer_err=$san_err) ====="; tail -60 "$log"; } >>"$OUT/failures_detail.txt"
    fi
  done
done
echo "== sanitizer check done $(date '+%F %T') ==" | tee -a "$OUT/console.log"
