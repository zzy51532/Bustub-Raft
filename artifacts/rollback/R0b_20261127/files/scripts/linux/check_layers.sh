#!/usr/bin/env bash
#
# D2/C2 分层检查：生产核心不允许反向依赖测试 harness（replicated_wal.h）。
#
# 允许 include replicated_wal.h 的只有 harness 自己、tools/ demo 与测试；
# src/include/replication 下的核心头（tcp_transport/wal_file/snapshot_file/wal_writer 等）
# 必须只依赖 wal_entry.h / raft_types.h / wal_storage.h。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

violations=0

# 1) 明确列出的核心头文件不得 include harness
for header in \
  src/include/replication/tcp_transport.h \
  src/include/replication/wal_file.h \
  src/include/replication/snapshot_file.h \
  src/include/replication/wal_writer.h \
  src/include/replication/wal_storage.h \
  src/include/replication/state_machine.h; do
  if [[ -f "$header" ]] && grep -q '#include "replication/replicated_wal.h"' "$header"; then
    echo "[layers] $header 仍依赖 replicated_wal.h" >&2
    violations=$((violations + 1))
  fi
done

# 2) src/（除 harness 自身）不得 include replicated_wal.h
while IFS= read -r file; do
  [[ "$file" == "src/replication/replicated_wal.cpp" ]] && continue
  # BusTub 的 LogManager 是数据库日志与复制层 harness 的集成点，按设计需要完整类型。
  [[ "$file" == "src/recovery/log_manager.cpp" ]] && continue
  if grep -q '#include "replication/replicated_wal.h"' "$file"; then
    echo "[layers] $file 依赖 replicated_wal.h（应改用 wal_entry.h/raft_types.h）" >&2
    violations=$((violations + 1))
  fi
done < <(grep -rl '#include "replication/replicated_wal.h"' src 2>/dev/null || true)

if [[ "$violations" -ne 0 ]]; then
  echo "[layers] 失败：$violations 处反向依赖" >&2
  exit 1
fi
echo "[layers] ok：core 不依赖 test harness"
