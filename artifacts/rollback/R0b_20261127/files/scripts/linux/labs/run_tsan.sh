#!/usr/bin/env bash
# 用 TSan 版跑三个复制相关测试，统计 data race 报告
cd ~/bustub || exit 1
export TSAN_OPTIONS="halt_on_error=0 exitcode=0"
for t in log_replication_test tcp_robustness_test replication_concurrency_test; do
  echo "===== $t ====="
  ./build-tsan/test/"$t" > /tmp/tsan_"$t".log 2>&1
  echo "test_exit=$?"
  echo "race_warnings=$(grep -c 'WARNING: ThreadSanitizer' /tmp/tsan_"$t".log || true)"
  grep -m1 -A3 'WARNING: ThreadSanitizer' /tmp/tsan_"$t".log || echo "(no race)"
  tail -2 /tmp/tsan_"$t".log
  echo
done
