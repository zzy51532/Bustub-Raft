#!/usr/bin/env bash
# 在 WSL 里排 demo：保留真实退出码，输出完整日志，并列出残留进程
cd /root/bustub || exit 1
PORT="${1:-18311}"
./build-linux/bin/replication-demo --base-port "$PORT" > /root/demo2.log 2>&1
code=$?
echo "exit_code=$code"
echo "--- demo log ---"
cat /root/demo2.log
echo "--- leftover daemons ---"
ps -eo pid,args | grep replicationd | grep -v grep || echo "(none)"
