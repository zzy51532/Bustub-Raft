#!/usr/bin/env bash
# 抓挂起测试的所有线程栈
pid=$(pgrep -f '^\./build-linux/test/log_replication_test' | head -1)
echo "pid=$pid"
if [ -z "$pid" ]; then
  echo "no running test"
  exit 1
fi
gdb -p "$pid" -batch -ex 'set pagination off' -ex 'thread apply all bt' 2>&1 | head -120
