#!/usr/bin/env bash
# P2-5b CLI 冒烟（--help / usage；不启动 server、不占端口）。逐条记录 rc，不因 rc 非 0 中断。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
EV="$ROOT/artifacts/rollback/P2_5b_20261202/_meta/evidence"
LOG="$EV/cli_smoke_final.log"
: > "$LOG"

run() {
  local name="$1"; shift
  set +e
  out=$("$@" 2>&1)
  rc=$?
  set -e
  {
    echo "--- $name (rc=$rc) ---"
    printf '%s\n' "$out" | head -6
    echo
  } >> "$LOG"
  printf '%-32s rc=%s\n' "$name" "$rc"
}

echo "== 二进制 ==" | tee -a "$LOG"
ls -l build-linux/bin/replicationd build-linux/bin/raftctl build-linux/bin/bustub-replica 2>&1 | tee -a "$LOG"
echo | tee -a "$LOG"

echo "== CLI =="
run "replicationd --help" ./build-linux/bin/replicationd --help
run "bustub-replica --help" ./build-linux/bin/bustub-replica --help
run "raftctl(no args -> usage)" ./build-linux/bin/raftctl
echo
echo "== 版本/行为关键行 ==" | tee -a "$LOG"
./build-linux/bin/replicationd --help 2>&1 | grep -m1 -E "usage: replicationd|protocol" | tee -a "$LOG" || true
./build-linux/bin/bustub-replica --help 2>&1 | grep -m1 -E "usage: bustub-replica" | tee -a "$LOG" || true
echo
echo "[smoke] DONE（replicationd/bustub-replica --help 预期 rc=0；raftctl 无参预期打印 usage 后退出非 0，属设计行为）"
