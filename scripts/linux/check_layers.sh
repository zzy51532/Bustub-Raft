#!/usr/bin/env bash
#
# D2/C2 分层检查：生产核心不允许反向依赖 legacy 测试 harness（replicated_wal）。
#
# P4b 起 `ReplicatedWal`（[[deprecated]]）编在独立 `bustub_legacy_replication`，不在生产库；
# P2-4 又把源码移入 `src/legacy/replication/` + `src/include/legacy/replication/`，由
# BUSTUB_ENABLE_LEGACY_REPLICATION 控制构建。允许 include 该 legacy 头的只有 harness 自身
# 与 test/ 下的 legacy 回归；`src/` 下的生产代码（含 recovery/log_manager）一律不得依赖。
#
# Phase 5 S3 追加第 3 条：下层（src/replication、src/include/replication）不得反向
# include 上层组合根 `bustub_replica/*`（依赖方向只能是 bustub_replica → replication）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

LEGACY_INCLUDE='#include "legacy/replication/replicated_wal.h"'
LEGACY_INCLUDE_OLD='#include "replication/replicated_wal.h"'

violations=0

# 1) 明确列出的核心头文件不得 include legacy harness
for header in \
  src/include/replication/tcp_transport.h \
  src/include/replication/wal_file.h \
  src/include/replication/snapshot_file.h \
  src/include/replication/wal_writer.h \
  src/include/replication/wal_storage.h \
  src/include/replication/state_machine.h \
  src/include/recovery/log_manager.h; do
  if [[ -f "$header" ]] && { grep -qF "$LEGACY_INCLUDE" "$header" || grep -qF "$LEGACY_INCLUDE_OLD" "$header"; }; then
    echo "[layers] $header 仍依赖 legacy replicated_wal.h" >&2
    violations=$((violations + 1))
  fi
done

# 2) src/（除 harness 自身）不得 include legacy harness（新路径或旧路径都算违规）
while IFS= read -r file; do
  [[ -z "$file" ]] && continue
  [[ "$file" == "src/legacy/replication/replicated_wal.cpp" ]] && continue
  if grep -qF "$LEGACY_INCLUDE" "$file" || grep -qF "$LEGACY_INCLUDE_OLD" "$file"; then
    echo "[layers] $file 依赖 legacy replicated_wal.h（生产代码应改用 wal_entry.h/raft_types.h；\\
legacy 只允许在 test/ 的 8 个 legacy 回归里 include）" >&2
    violations=$((violations + 1))
  fi
done < <(grep -rlF "replicated_wal.h" src 2>/dev/null || true)

# 3) Phase 5 S3：下层不得反向依赖上层组合根（doc22 §2.4）
#    依赖方向只能是 bustub_replica → replication；`src/replication` / `src/include/replication`
#    里出现 `#include "bustub_replica/..."` 就是把组合根塞回了下层，会造成循环层依赖。
while IFS= read -r file; do
  echo "[layers] $file 反向依赖 bustub_replica/*（组合根必须留在上层）" >&2
  violations=$((violations + 1))
done < <(grep -rl '#include "bustub_replica/' src/replication src/include/replication 2>/dev/null || true)

if [[ "$violations" -ne 0 ]]; then
  echo "[layers] 失败：$violations 处反向依赖" >&2
  exit 1
fi
echo "[layers] ok：core 不依赖 legacy harness（新路径 src/legacy/replication）；下层不依赖 bustub_replica/*"
