#!/usr/bin/env bash
# 清理 P1-4 flake 证据体量：保留 summary/tsv/失败日志/代表性样本，删除其余通过日志。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT/artifacts/p1_4/flake" || exit 1

keep=(
  baseline_idle/replica_no_setter_after_start_test.summary.txt
  baseline_idle/chunked_snapshot_test.summary.txt
  baseline_idle/cluster_faults_test.summary.txt
  baseline_idle/replica_no_setter_after_start_test.runs.tsv
  baseline_idle/chunked_snapshot_test.runs.tsv
  baseline_idle/cluster_faults_test.runs.tsv
  baseline_idle/replica_no_setter_after_start_test.run028.log
  baseline_idle/chunked_snapshot_test.run019.log
  replica_extra_idle/replica_no_setter_after_start_test.summary.txt
  replica_extra_idle/replica_no_setter_after_start_test.runs.tsv
  replica_extra_idle/replica_no_setter_after_start_test.run010.log
  replica_extra_idle/replica_no_setter_after_start_test.run049.log
  postfix_idle/chunked_snapshot_test.summary.txt
  postfix_idle/chunked_snapshot_test.runs.tsv
  postfix_idle/cluster_faults_test.summary.txt
  postfix_idle/cluster_faults_test.runs.tsv
  postfix_idle/chunked_snapshot_test.run001.log
  postfix_idle/cluster_faults_test.run001.log
  postfix_loaded/chunked_snapshot_test.summary.txt
  postfix_loaded/chunked_snapshot_test.runs.tsv
  postfix_loaded/cluster_faults_test.summary.txt
  postfix_loaded/cluster_faults_test.runs.tsv
  postfix_loaded/chunked_snapshot_test.run001.log
  postfix_loaded/cluster_faults_test.run001.log
  hang_backtrace/hang.42.log
  hang_backtrace_loaded/hangload.1.log
  hang_lockdiag/hangdiag.1.log
  tsan_repro/tsan.1.log
)
for f in $(find . -name "*.log" | sed 's|^\./||'); do
  found=0
  for k in "${keep[@]}"; do
    [ "$f" = "$k" ] && found=1 && break
  done
  [ "$found" -eq 0 ] && rm -f "$f"
done
echo "剩余日志：$(find . -name '*.log' | wc -l)；总大小：$(du -sh . | cut -f1)"
