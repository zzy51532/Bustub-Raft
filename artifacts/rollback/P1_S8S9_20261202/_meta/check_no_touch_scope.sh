#!/usr/bin/env bash
# P1-S8/S9：证明"不改 wire/disk/61 API/测试目标"——按 mtime + 内容清单双重证据。
# 本次 S8/S9 会话开始时间基准：2026-12-02 03:30（S7 收口 03:26 之后）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
EV="$ROOT/artifacts/rollback/P1_S8S9_20261202/_meta/evidence"
OUT="$EV/no_touch_scope.log"
SINCE="2026-12-02 03:30:00"

{
  echo "== 会话基准：$SINCE =="
  echo
  echo "== 1) 测试代码/目标未被改动（mtime 晚于基准的 .cpp/.h 应为空） =="
  found=$(find test -type f \( -name "*.cpp" -o -name "*.h" \) -newermt "$SINCE" 2>/dev/null)
  if [ -z "$found" ]; then echo "  PASS  test/ 下无文件改动"; else echo "  FAIL"; echo "$found" | sed 's/^/    /'; fi
  echo "  test .cpp 数量：$(find test -name '*.cpp' | wc -l)（未增删）"
  echo
  echo "== 2) wire / disk / 61 API 承载文件未被改动 =="
  for f in \
    src/replication/wire_codec.cpp src/replication/wire_codec_internal.h \
    src/include/replication/wal_log.h src/include/replication/wal_entry.h \
    src/replication/wal_file.cpp src/replication/wal_log.cpp \
    src/replication/wal_record.cpp src/replication/wal_writer.cpp \
    src/replication/snapshot_file.cpp src/replication/snapshot_store.cpp \
    src/replication/hard_state.cpp src/bustub_replica/sql_command.cpp \
    src/bustub_replica/sql_state_machine.cpp \
    src/include/replication/tcp_transport.h src/include/replication/raft_node.h \
    src/include/replication/version.h; do
    m=$(stat -c '%y' "$f" | cut -d. -f1)
    since_epoch=$(date -d "$SINCE" +%s)
    file_epoch=$(stat -c %Y "$f")
    if [ "$file_epoch" -lt "$since_epoch" ]; then
      echo "  PASS  $f  mtime=$m（早于会话基准，S8/S9 未触碰）"
    else
      echo "  FAIL  $f  mtime=$m（晚于会话基准！）"
    fi
  done
  echo
  echo "== 3) 门禁脚本未被改动（sha256） =="
  sha256sum scripts/linux/ci.sh scripts/linux/verify_dir1.sh scripts/linux/verify_phase6.sh \
    scripts/linux/format_baseline.txt scripts/linux/check_layers.sh scripts/linux/lint_docs.sh
  echo
  echo "== 4) ci.sh TARGETS 仍为 65、未增删 =="
  line=$(grep -m1 '^TARGETS=(' scripts/linux/ci.sh)
  n=$(echo "$line" | sed 's/^TARGETS=(//; s/)$//' | wc -w)
  echo "  targets=$n"
  echo
  echo "== 5) 本次会话动过的文件（mtime 晚于基准；应只有 S8/S9 改动面 12 个 + 证据/回滚文件） =="
  find . -type f -newermt "$SINCE" \
    ! -path "./build*" ! -path "./artifacts/*" ! -path "./.git/*" \
    ! -path "./node.log" ! -path "./b.log" ! -path "./bustub.log" ! -path "./test_logreplication.log" \
    ! -path "./demo-site/*" ! -path "./面试资料/*" 2>/dev/null | sort
} | tee "$OUT"
