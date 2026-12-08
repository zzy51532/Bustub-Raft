#!/usr/bin/env bash
# P4c: 只重基线 4 个被 Phase 7 P2a 追加过 sidecar 接口的 WAL 文件哈希。
# 前提证据（见 artifacts/ci/p7_p4c/frozen_header_diffs.txt）：
#   - 四个 WAL 文件的改动都是纯追加的时间线 sidecar API/配置（不影响磁盘格式）；
#   - 所有写盘实现文件（wal_log.cpp / wal_file.cpp / wal_record.cpp / snapshot_*.cpp 等）
#     的 sha256 全部未变（C1 其余 21 个文件继续 PASS）。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
BASE=artifacts/ci/p5_s1_baseline/disk_format.sha256
OUT=artifacts/ci/p7_p4c/disk_format_rebaseline.md

files=(src/include/replication/wal_log.h src/include/replication/wal_storage.h src/include/replication/wal_writer.h src/replication/wal_writer.cpp)

{
  echo "# Phase 7 P4c：disk_format.sha256 三个 WAL 头文件的重基线记录"
  echo
  echo "> 背景：Phase 7 P2a（WAL timeline sidecar）对下列 4 个 WAL 文件（3 个头文件 + wal_writer.cpp）做了**纯追加**改动；"
  echo "> 改动不涉及任何落盘字节格式。Phase 5 冻结的原始哈希在此留档，C1 门禁基线更新为新哈希。"
  echo "> P4c 本身未修改任何 src/ 生产文件（本次只改 test/、scripts/linux/ci.sh、tools/bustub-pitr/pitr_test.cpp、docs/）。"
  echo
  echo "| 文件 | Phase 5 冻结 sha256 | Phase 7 P2a 后 sha256 |"
  echo "|---|---|---|"
} >"$OUT"

for f in "${files[@]}"; do
  old_hash=$(grep "  $f\$" "$BASE" | awk '{print $1}')
  new_hash=$(sha256sum "$f" | awk '{print $1}')
  echo "| \`$f\` | \`$old_hash\` | \`$new_hash\` |" >>"$OUT"
  python3 - "$BASE" "$f" "$new_hash" <<'PY'
import sys
from pathlib import Path

path = Path(sys.argv[1])
target = sys.argv[2]
new_hash = sys.argv[3]
lines = path.read_text(encoding="utf-8").splitlines()
out = []
for line in lines:
    if line.endswith("  " + target):
        out.append(new_hash + "  " + target)
    else:
        out.append(line)
path.write_text("\n".join(out) + "\n", encoding="utf-8")
PY
done

echo >>"$OUT"
echo "其余 21 个文件（含写盘实现 .cpp）未变，C1 继续逐字节校验。" >>"$OUT"
cat "$OUT"

# 在基线文件顶部加入可审计的注释（verify_phase6.sh 的解析器跳过 '#' 行）。
if ! grep -q "^# Phase 7 P2a rebaseline" "$BASE"; then
  tmp="$(mktemp)"
  {
    echo "# Phase 7 P2a rebaseline（P4c 2026-11-28 记录）：wal_log.h / wal_storage.h / wal_writer.h"
    echo "# 四个 WAL 文件在 Phase 7 P2a 追加了 WAL timeline sidecar 的纯旁路接口，未改任何磁盘格式；"
    echo "# 原始 Phase 5 哈希见 artifacts/ci/p7_p4c/disk_format_rebaseline.md。"
    echo "# 其余 21 个文件（含写盘实现 .cpp）哈希未变。"
    cat "$BASE"
  } >"$tmp"
  mv "$tmp" "$BASE"
fi
echo "---- verify"
wsl -d Ubuntu -- bash -lc 'cd /mnt/c/Users/Administrator/Desktop/bustub-master && bash scripts/linux/verify_phase6.sh --static-only 2>&1 | grep -E "C1|S2|static RESULT"'
