#!/usr/bin/env bash
# T13 / S5d：汇总最终证据（final.diff / after.sha256 / linecounts / move 校验日志）。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t13_s5d"
BK=/mnt/c/Users/Administrator/AppData/Local/Temp/t13_backup
cd "$ROOT" || exit 1

{
  echo "=== before (R5d_before = S5c 完成树, %TEMP%\\t13_backup) ==="
  wc -l "$BK/tcp_transport.h" "$BK/tcp_transport.cpp" "$BK/raft_node.h" "$BK/raft_node.cpp"
  echo "=== after (R5d_after, 本工作区) ==="
  wc -l src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp \
        src/include/replication/raft_node.h src/replication/raft_node.cpp
  echo "=== raft_core_. 引用数（tcp_transport.cpp，S5e 待清） ==="
  echo -n "after:  "; grep -c "raft_core_\." src/replication/tcp_transport.cpp
  echo -n "before: "; grep -c "raft_core_\." "$BK/tcp_transport.cpp"
} >"$OUT/linecounts.txt"

: >"$OUT/final.diff"
for pair in "tcp_transport.h:src/include/replication/tcp_transport.h" \
            "tcp_transport.cpp:src/replication/tcp_transport.cpp" \
            "raft_node.h:src/include/replication/raft_node.h" \
            "raft_node.cpp:src/replication/raft_node.cpp"; do
  name=${pair%%:*}
  cur=${pair#*:}
  diff -u --label "a/$cur" --label "b/$cur" "$BK/$name" "$cur" >>"$OUT/final.diff"
done
echo "diff_lines=$(wc -l < "$OUT/final.diff")"

sha256sum src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp \
         src/include/replication/raft_node.h src/replication/raft_node.cpp >"$OUT/after.sha256"
echo "=== after.sha256 ==="
cat "$OUT/after.sha256"

python3 "$OUT/verify_move.py" >"$OUT/logs/verify_move.log" 2>&1
echo "verify_move_exit=$?"
tail -9 "$OUT/logs/verify_move.log"

ls -l --time-style=long-iso "$BK" >"$OUT/backup_listing.txt"
echo "=== linecounts ==="
cat "$OUT/linecounts.txt"
echo "EVIDENCE_DONE"
