#!/usr/bin/env bash
# P2 最终验证：覆盖率阶段复测（清理 P2-4 前遗留的 legacy 孤儿 .gcda 后，按 ci.sh 同口径重算）。
# 背景：ci.sh 全量首跑 coverage 阶段红，根因 = build-cov 中 8 个 legacy target + legacy 库的
# 旧 .gcda（源文件已移出 src/replication/ 或行数变化），lcov --capture 报 range 错误。
# 本脚本只删孤儿 .gcda + 重跑 lcov 采集/门禁计算，不重跑测试、不改 ci.sh 门禁口径。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
EV="$ROOT/artifacts/rollback/P2_final_20261202/_meta/evidence/coverage_rerun"
mkdir -p "$EV"
cd "$ROOT" || exit 2

LEGACY_RE='/(log_replication_test|replication_concurrency_test|wal_file_test|idempotency_test|election_test|snapshot_test|partition_test|compaction_test)\.dir/|/bustub_legacy_replication\.dir/'
echo "== 1) 找出并删除 P2-4 前遗留的 legacy 孤儿 .gcda ==" | tee "$EV/coverage_rerun.log"
find build-cov -name '*.gcda' | grep -E "$LEGACY_RE" | sort >"$EV/orphan_gcda.txt"
echo "orphan_gcda_count=$(wc -l <"$EV/orphan_gcda.txt")" | tee -a "$EV/coverage_rerun.log"
cat "$EV/orphan_gcda.txt" | tee -a "$EV/coverage_rerun.log"
xargs -r rm -f <"$EV/orphan_gcda.txt"
echo "remain_gcda=$(find build-cov -name '*.gcda' | wc -l)" | tee -a "$EV/coverage_rerun.log"

echo "== 2) lcov capture ==" | tee -a "$EV/coverage_rerun.log"
IGN="inconsistent,corrupt,missing,unused,source,mismatch,negative,gcov,format,deprecated"
cov_rc=0
lcov --capture --directory build-cov --output-file /tmp/ci_cov.info --rc branch_coverage=1 \
  --ignore-errors "$IGN" >"$EV/lcov_capture.log" 2>&1 || cov_rc=1
grep -E 'lcov: (ERROR|WARNING)' "$EV/lcov_capture.log" | tail -5 | tee -a "$EV/coverage_rerun.log"
echo "capture_rc=$cov_rc" | tee -a "$EV/coverage_rerun.log"

lcov --extract /tmp/ci_cov.info "$ROOT/src/replication/*" --output-file /tmp/ci_cov_repl.info \
  --rc branch_coverage=1 --ignore-errors "$IGN" >"$EV/lcov_extract_repl.log" 2>&1 || cov_rc=1
lcov --extract /tmp/ci_cov.info "$ROOT/src/bustub_replica/*" --output-file /tmp/ci_cov_replica.info \
  --rc branch_coverage=1 --ignore-errors "$IGN" >"$EV/lcov_extract_replica.log" 2>&1 || cov_rc=1
lcov -a /tmp/ci_cov_repl.info -a /tmp/ci_cov_replica.info -o /tmp/ci_cov_combined.info \
  --rc branch_coverage=1 --ignore-errors "$IGN" >"$EV/lcov_combine.log" 2>&1 || cov_rc=1
NEW_FILES=(src/replication/status.cpp src/replication/object_store.cpp src/replication/local_object_store.cpp src/replication/s3_object_store.cpp src/replication/snapshot_archiver.cpp src/replication/wal_archive.cpp src/replication/wal_timeline.cpp src/bustub_replica/archive_coordinator.cpp src/bustub_replica/replica_archive_service.cpp)
new_extract_args=()
for new_file in "${NEW_FILES[@]}"; do new_extract_args+=("$ROOT/$new_file"); done
lcov --extract /tmp/ci_cov_combined.info "${new_extract_args[@]}" --output-file /tmp/ci_cov_new.info \
  --rc branch_coverage=1 --ignore-errors "$IGN" >"$EV/lcov_extract_new.log" 2>&1 || cov_rc=1

info_totals() { awk -F: '/^LF:/{lf+=$2} /^LH:/{lh+=$2} END{printf "%d %d", lh+0, lf+0}' "$1"; }
read -r repl_lh repl_lf < <(info_totals /tmp/ci_cov_repl.info)
read -r new_lh new_lf < <(info_totals /tmp/ci_cov_new.info)
read -r replica_lh replica_lf < <(info_totals /tmp/ci_cov_replica.info)
read -r comb_lh comb_lf < <(info_totals /tmp/ci_cov_combined.info)
cov_rates() { awk -v h="$1" -v l="$2" 'BEGIN{printf "%.1f", (l == 0 ? 0 : 100.0 * h / l)}'; }
repl_gate_ok=$(awk -v h="$repl_lh" -v l="$repl_lf" -v gate=83.7 'BEGIN{print (l > 0 && 100.0 * h / l >= gate) ? 1 : 0}')
new_gate_ok=$(awk -v h="$new_lh" -v l="$new_lf" -v gate=80.0 'BEGIN{print (l > 0 && 100.0 * h / l >= gate) ? 1 : 0}')

{
  echo "cov_rc=$cov_rc"
  echo "src/replication lines $(cov_rates "$repl_lh" "$repl_lf")% (${repl_lh}/${repl_lf}) gate>=83.7 -> $([ "$repl_gate_ok" = 1 ] && echo PASS || echo FAIL)"
  echo "new-files lines $(cov_rates "$new_lh" "$new_lf")% (${new_lh}/${new_lf}) gate>=80.0 -> $([ "$new_gate_ok" = 1 ] && echo PASS || echo FAIL)"
  echo "src/bustub_replica lines $(cov_rates "$replica_lh" "$replica_lf")% (${replica_lh}/${replica_lf})"
  echo "combined lines $(cov_rates "$comb_lh" "$comb_lf")% (${comb_lh}/${comb_lf})"
  echo "RESULT: $([ "$cov_rc" -eq 0 ] && [ "$repl_gate_ok" = 1 ] && [ "$new_gate_ok" = 1 ] && echo PASS || echo FAIL)"
} | tee -a "$EV/coverage_rerun.log"
cp -f /tmp/ci_cov*.info "$EV/" 2>/dev/null || true
echo "COVERAGE_RERUN_DONE"
