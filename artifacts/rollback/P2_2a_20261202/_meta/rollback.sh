#!/usr/bin/env bash
#
# P2-2a 回滚脚本：把本批改过的文件逐字节还原到仓库根，并删除本批新建的探针文件。
#
# 用法：
#   bash artifacts/rollback/P2_2a_20261202/_meta/rollback.sh --yes
#
# 行为：
#   1) 校验 files/ 副本与 SHA256SUMS；
#   2) 按 FILELIST.tsv 的仓库相对路径 cp -p 还原；
#   3) 删除本批新建的 src/include/replication/replica_probe.h / src/replication/replica_probe.cpp
#      （基线与副本中不存在）；
#   4) 还原后校验仓库内文件 sha256 == SHA256SUMS；
#   5) 提示：恢复后 tcp_transport.h 重新 friend 自由函数 ProbeReplicaServer、
#      readiness.h/.cpp 重新持有 ReplicaProbeResult/ProbeReplicaServer，
#      replica_readiness.cpp 恢复 include tcp_transport.h，CMake 与测试恢复原状。
#
# 退出码：0 = 还原成功；1 = 校验失败；2 = 用法错误。
set -uo pipefail
BASE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(cd "$BASE/../../.." && pwd)"
NEW_FILES=(
  "src/include/replication/replica_probe.h"
  "src/replication/replica_probe.cpp"
)

if [[ "${1:-}" != "--yes" ]]; then
  echo "用法：bash $0 --yes" >&2
  exit 2
fi
if [[ "$(basename "$BASE")" != "P2_2a_20261202" ]]; then
  echo "[rollback] 目录名异常：$BASE" >&2
  exit 1
fi

cd "$BASE" || exit 1
if ! sha256sum -c SHA256SUMS >/tmp/p2_2a_rollback_verify_before.log 2>&1; then
  echo "[rollback] 基线副本校验失败：见 /tmp/p2_2a_rollback_verify_before.log" >&2
  exit 1
fi
echo "[rollback] 基线副本校验 OK（$(grep -c ': OK' /tmp/p2_2a_rollback_verify_before.log) 个文件）"

restored=0
while IFS=$'\t' read -r path _bytes _mtime _sha; do
  [[ "$path" == "path" || -z "$path" ]] && continue
  src="$BASE/files/$path"
  dst="$ROOT/$path"
  if [[ ! -f "$src" ]]; then
    echo "[rollback] 缺少副本：$src" >&2
    exit 1
  fi
  mkdir -p "$(dirname "$dst")"
  cp -p "$src" "$dst" || exit 1
  restored=$((restored + 1))
done <FILELIST.tsv
echo "[rollback] 已还原 $restored 个文件到 $ROOT"

for new_file in "${NEW_FILES[@]}"; do
  if [[ -f "$ROOT/$new_file" ]]; then
    rm -f "$ROOT/$new_file" || exit 1
    echo "[rollback] 已删除本批新建文件：$new_file"
  fi
done

rc=0
while IFS=$'\t' read -r path _bytes _mtime sha; do
  [[ "$path" == "path" || -z "$path" ]] && continue
  actual=$(sha256sum "$ROOT/$path")
  actual="${actual%% *}"
  if [[ "$actual" != "$sha" ]]; then
    echo "[rollback] 还原后哈希不符：$path" >&2
    rc=1
  fi
done <FILELIST.tsv
if [[ "$rc" -ne 0 ]]; then
  echo "[rollback] FAILED" >&2
  exit 1
fi
echo "[rollback] 还原后 $restored/$restored sha256 校验 OK（P2-2a 基线已恢复）"
echo "[rollback] 建议：bash scripts/linux/verify_dir1.sh --static-only && bash scripts/linux/verify_phase6.sh --static-only 复核"
exit 0
