#!/usr/bin/env bash
# 排查挂起的 TCP 测试：打印线程等待点 + 端口连接状态
cd /root/bustub || exit 1
timeout 25 ./build-linux/test/log_replication_test \
  --gtest_filter=LogReplicationTest.TcpReplicationCommitsOnMajority > /root/t1.log 2>&1 &
sleep 8

pid=$(pgrep -f '^\./build-linux/test/log_replication_test' | head -1)
echo "pid=$pid"
if [ -n "$pid" ]; then
  for t in /proc/"$pid"/task/*; do
    tid=$(basename "$t")
    comm=$(cat "$t/comm" 2>/dev/null)
    wchan=$(cat "$t/wchan" 2>/dev/null)
    echo "  tid=$tid comm=$comm wchan=$wchan"
  done
fi

echo "--- sockets on 1710x ---"
ss -tnp 2>/dev/null | grep -E '1710[0-9]' || echo "(none)"

echo "--- log tail ---"
tail -5 /root/t1.log
