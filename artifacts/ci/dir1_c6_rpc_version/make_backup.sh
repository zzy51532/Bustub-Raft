#!/usr/bin/env bash
# 方向一 C6（SQL RPC 版本协商）：改动前备份 + 冻结面基线哈希
#
# 备份目录：%TEMP%\dir1_c6_backup
#   MSYS2 里 /tmp == C:\Users\<user>\AppData\Local\Temp，因此 /tmp/dir1_c6_backup 就是 %TEMP%\dir1_c6_backup。
#   备份保留仓库相对路径（如 src/include/replication/tcp_transport.h），SHA256SUMS 用 ./ 前缀，
#   恢复方式：tar -xzf backup_*.tar.gz -C <repo-root>。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$ROOT" || exit 1

# MSYS2：TEMP 是 Windows 形式，/tmp 映射到同一个 Windows 临时目录；统一用 /tmp 以便 tar/sha256sum。
BACKUP_ROOT="/tmp/dir1_c6_backup"
mkdir -p "$BACKUP_ROOT"
rm -rf "$BACKUP_ROOT/src" "$BACKUP_ROOT/test" "$BACKUP_ROOT/tools"
rm -f "$BACKUP_ROOT"/SHA256SUMS "$BACKUP_ROOT"/SHA256SUMS.after "$BACKUP_ROOT"/NEW_FILES.txt \
      "$BACKUP_ROOT"/frozen_surface_before.txt "$BACKUP_ROOT"/backup_*.tar.gz

FILES=(
  src/include/replication/tcp_transport.h
  src/replication/tcp_transport.cpp
  src/include/replication/client_messages.h
  src/include/replication/client_transport.h
  src/include/replication/tcp_client_transport.h
  src/include/replication/in_memory_raft_transport.h
  tools/bustub-sql-client/main.cpp
  tools/bustub-replica/main.cpp
  tools/bustub-replica/options.cpp
  tools/bustub-replica/options.h
  test/CMakeLists.txt
  test/replica/sql_replica_service_test.cpp
  test/replica/replica_sql_e2e_test.cpp
  test/replica/s4_lifecycle_regression_test.cpp
  test/replica/transport_port_test.cpp
)

for f in "${FILES[@]}"; do
  mkdir -p "$BACKUP_ROOT/$(dirname "$f")"
  cp -p "$ROOT/$f" "$BACKUP_ROOT/$f"
done

echo "test/replica/sql_rpc_version_test.cpp: NEW FILE (改动前不存在，待新增)" > "$BACKUP_ROOT/NEW_FILES.txt"

(
  cd "$BACKUP_ROOT"
  printf '%s\n' "${FILES[@]}" | sed 's|^|./|' | xargs sha256sum > SHA256SUMS
)
cp -p "$BACKUP_ROOT/SHA256SUMS" "$BACKUP_ROOT/SHA256SUMS.after"

# 冻结面基线：CMake 核心 / 61 API / disk 25 / wire 头（改动前后应逐字一致；生成物与本任务无关的保持同值）
{
  echo "== CMake core (expect unchanged) =="
  sha256sum CMakeLists.txt src/CMakeLists.txt test/CMakeLists.txt tools/CMakeLists.txt \
            tools/bustub-sql-client/CMakeLists.txt tools/bustub-replica/CMakeLists.txt
  echo
  echo "== 61 API baseline artifact (expect unchanged) =="
  sha256sum artifacts/ci/t16_s6/public_api_61.txt
  echo
  echo "== disk 25 manifest (expect unchanged) =="
  sha256sum artifacts/ci/p5_s1_baseline/disk_format.sha256
  echo
  echo "== wire-adjacent source before change =="
  sha256sum src/include/replication/raft_messages.h src/include/replication/client_messages.h \
            src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp \
            src/include/replication/version.h
} > "$BACKUP_ROOT/frozen_surface_before.txt"

# tar 整包（相对仓库路径；tar -xzf 到仓库根即可还原）
STAMP="$(date -u +%Y%m%d_%H%M%S)"
tar -czf "$BACKUP_ROOT/backup_${STAMP}.tar.gz" -C "$BACKUP_ROOT" src test tools SHA256SUMS NEW_FILES.txt frozen_surface_before.txt

echo "backup dir: $BACKUP_ROOT"
ls -1 "$BACKUP_ROOT" | sed -n '1,20p'
echo
( cd "$BACKUP_ROOT" && sha256sum -c SHA256SUMS ) | tail -5
echo "file count: $(find "$BACKUP_ROOT/src" "$BACKUP_ROOT/test" "$BACKUP_ROOT/tools" -type f | wc -l)"
echo "tar: $(ls "$BACKUP_ROOT"/backup_*.tar.gz)"
