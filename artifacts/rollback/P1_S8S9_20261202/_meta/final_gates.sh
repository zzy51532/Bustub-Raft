#!/usr/bin/env bash
# P1-S9 最终门禁复验（S8/S9 文档全部落盘后）：4 个静态门禁 + format（改动/新增 17 文件）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
EV="$ROOT/artifacts/rollback/P1_S8S9_20261202/_meta/evidence"
mkdir -p "$EV"
rc=0

echo "== 1) verify_dir1.sh --static-only =="
bash scripts/linux/verify_dir1.sh --static-only >"$EV/final_verify_dir1.log" 2>&1
r=$?; echo "  rc=$r"; tail -1 "$EV/final_verify_dir1.log"; [ $r -eq 0 ] || rc=1

echo "== 2) verify_phase6.sh --static-only =="
bash scripts/linux/verify_phase6.sh --static-only >"$EV/final_verify_phase6.log" 2>&1
r=$?; echo "  rc=$r"; tail -1 "$EV/final_verify_phase6.log"; [ $r -eq 0 ] || rc=1

echo "== 3) check_layers.sh =="
bash scripts/linux/check_layers.sh >"$EV/final_check_layers.log" 2>&1
r=$?; echo "  rc=$r"; tail -1 "$EV/final_check_layers.log"; [ $r -eq 0 ] || rc=1

echo "== 4) lint_docs（scripts/lint_docs.py） =="
python3 scripts/lint_docs.py >"$EV/final_lint_docs.log" 2>&1
r=$?; echo "  rc=$r"; tail -1 "$EV/final_lint_docs.log"; [ $r -eq 0 ] || rc=1

echo "== 5) format --files（2 旧 .cpp + 11 新 .cpp + 4 内部头） =="
FILES=(
  src/replication/tcp_transport.cpp src/replication/raft_node.cpp
  src/replication/raft_recovery.cpp src/replication/raft_apply.cpp src/replication/raft_election.cpp
  src/replication/raft_replication.cpp src/replication/raft_read.cpp src/replication/raft_snapshot.cpp
  src/replication/wire_codec.cpp src/replication/replica_server.cpp src/replication/replica_server_serve.cpp
  src/replication/socket_posix.cpp src/replication/socket_win32.cpp
  src/replication/socket_internal.h src/replication/wire_codec_internal.h
  src/replication/replica_server_internal.h src/replication/raft_node_internal.h
)
bash scripts/linux/format_check.sh --files "${FILES[@]}" >"$EV/final_format_files.log" 2>&1
r=$?; echo "  rc=$r"; tail -1 "$EV/final_format_files.log"; [ $r -eq 0 ] || rc=1

echo
echo "FINAL GATES: $([ $rc -eq 0 ] && echo PASS || echo FAILED)"
exit "$rc"
