#!/usr/bin/env bash
# T14 / S5e 证据生成（MSYS bash：Windows 侧路径）。
# 只读取/记录，不改源码；产物全部落在 artifacts/ci/t14_s5e/。
set -uo pipefail

ROOT=/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t14_s5e"
BACKUP=/c/Users/Administrator/AppData/Local/Temp/t14_backup
cd "$ROOT" || exit 1

# 1) before/after 哈希
sha256sum "$OUT"/before/tcp_transport.h "$OUT"/before/tcp_transport.cpp "$OUT"/before/raft_node.h "$OUT"/before/raft_node.cpp \
  | sed 's#'"$OUT"'/before/#src/include/replication/#; s#  src/include/replication/tcp_transport.cpp#  src/replication/tcp_transport.cpp#; s#  src/include/replication/raft_node.cpp#  src/replication/raft_node.cpp#' \
  >"$OUT/before.sha256"
sha256sum src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp src/include/replication/raft_node.h src/replication/raft_node.cpp \
  >"$OUT/after.sha256"

# 2) 组合 diff（R5e_before = S5d 完成树）
: >"$OUT/final.diff"
for pair in \
  "tcp_transport.h src/include/replication/tcp_transport.h" \
  "tcp_transport.cpp src/replication/tcp_transport.cpp" \
  "raft_node.h src/include/replication/raft_node.h" \
  "raft_node.cpp src/replication/raft_node.cpp"; do
  set -- $pair
  diff -u --label "a/src/$2" --label "b/src/$2" "$OUT/before/$1" "$2" >>"$OUT/final.diff" || true
done

# 3) 行数
{
  echo "=== before (R5e_before = S5d 完成树, %TEMP%\\t14_backup) ==="
  ( cd "$OUT/before" && wc -l tcp_transport.h tcp_transport.cpp raft_node.h raft_node.cpp )
  echo "=== after (R5e_after, 本工作区) ==="
  ( cd src && wc -l include/replication/tcp_transport.h replication/tcp_transport.cpp include/replication/raft_node.h replication/raft_node.cpp )
  echo "=== 迁移后残留的 raft_core_ / RaftCore 代码引用（期望：Facade 两个文件 0 个 raft_core_） ==="
  echo "tcp_transport.h raft_core_: $(grep -c raft_core_ src/include/replication/tcp_transport.h || true)"
  echo "tcp_transport.cpp raft_core_: $(grep -c raft_core_ src/replication/tcp_transport.cpp || true)"
  echo "raft_node.h raft_core_ (历史注释): $(grep -c raft_core_ src/include/replication/raft_node.h || true)"
  echo "raft_node.cpp raft_core_ (历史注释): $(grep -c raft_core_ src/replication/raft_node.cpp || true)"
  echo "MutableCore: $(grep -rc MutableCore src/include/replication/raft_node.h src/replication/raft_node.cpp | tr '\n' ' ')"
} >"$OUT/linecounts.txt"

# 4) 备份清单
{
  echo "# backup_dir=%TEMP%\\t14_backup  (C:/Users/Administrator/AppData/Local/Temp/t14_backup)"
  ls -l --time-style=full-iso "$BACKUP"
  echo
  sha256sum "$BACKUP"/*
} >"$OUT/backup_listing.txt"

# 5) 结果汇总
{
  echo "run_at=$(date -Ins)"
  echo "tree_sha256:"
  cat "$OUT/after.sha256"
  echo
  echo "targets: exit_code passed_count"
  cat "$OUT"/logs/round1.log
  echo
  echo "round2 (repeat):"
  cat "$OUT"/logs/round2.log
  echo
  echo "extra:"
  cat "$OUT"/logs/extra.log
  echo
  echo "extra2 (附加回归，非任务指定):"
  cat "$OUT"/logs/extra2.log
  echo
  echo "unit（RaftNode 直接相关单测）:"
  cat "$OUT"/logs/unit.log 2>/dev/null || true
  echo "layers: $(cat "$OUT"/logs/check_layers.log 2>/dev/null | tail -1)"
  echo
  echo "build.log warning/error lines: $(grep -cE '(^|: )(warning|error):' "$OUT"/logs/build.log || true)"
  echo "build_libbustub.log warning/error lines: $(grep -cE '(^|: )(warning|error):' "$OUT"/logs/build_libbustub.log || true)"
  echo "build_extra.log warning/error lines: $(grep -cE '(^|: )(warning|error):' "$OUT"/logs/build_extra.log || true)"
  echo "build_extra2.log warning/error lines: $(grep -cE '(^|: )(warning|error):' "$OUT"/logs/build_extra2.log || true)"
} >"$OUT/results.txt"

# 6) 范围证据：src/test/tools 下 S5e 期间被修改的文件（期望只有 4 个）；build/ 与 snapshot_service 未动
{
  echo "=== files newer than 2026-11-27 17:50 under src test tools CMakeLists.txt test/CMakeLists.txt ==="
  find src test tools CMakeLists.txt test/CMakeLists.txt -newermt "2026-11-27 17:50:00" -type f | sort
  echo
  echo "=== protected: build/ files newer than 2026-11-27 17:50 (期望为空) ==="
  find build -newermt "2026-11-27 17:50:00" -type f | head -20
  echo
  echo "=== protected: snapshot_service.* mtime (期望仍是 09:57/11:00 量级，未在本步改动) ==="
  ls -l --time-style=full-iso src/replication/snapshot_service.cpp src/include/replication/snapshot_service.h
  echo
  echo "=== CMakeLists mtime (期望未改) ==="
  ls -l --time-style=full-iso CMakeLists.txt test/CMakeLists.txt
} >"$OUT/scope.txt"

echo "EVIDENCE_OK"
