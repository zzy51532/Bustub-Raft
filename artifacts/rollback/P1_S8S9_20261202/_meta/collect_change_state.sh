#!/usr/bin/env bash
# P1-S8/S9：收集改动面状态（before=回滚基线副本 / after=当前工作区），生成 after_files.sha256 与 change_table。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
ROLL="$ROOT/artifacts/rollback/P1_S8S9_20261202"
EV="$ROLL/_meta/evidence"
mkdir -p "$EV"

FILES=(
  src/replication/raft_node.cpp
  src/replication/CMakeLists.txt
  docs/代码阅读地图.md
  README.md
  scripts/run_project_step_by_step.py
  docs/整合/36_系统总体结构.md
  docs/整合/_drafts/48b_readme_code_map.md
  docs/整合/49_代码可读性重构计划.md
  docs/整合/00_总纲.md
  docs/整合/48_展示收口方案.md
  docs/README.md
  docs/整合/50_P1代码拆分完成报告.md
)

echo -e "file\tbefore_lines\tafter_lines\tbefore_sha256\tafter_sha256\tchanged" >"$EV/change_table.tsv"
echo -e "file\tafter_sha256\tafter_bytes\tafter_lines" >"$ROLL/_meta/after_files.sha256.tsv"
for f in "${FILES[@]}"; do
  if [ -f "$ROLL/files/$f" ]; then
    bl=$(wc -l <"$ROLL/files/$f")
    bh=$(sha256sum "$ROLL/files/$f" | awk '{print $1}')
  else
    bl=0; bh="(new)"
  fi
  if [ -f "$f" ]; then
    al=$(wc -l <"$f")
    ah=$(sha256sum "$f" | awk '{print $1}')
    ab=$(stat -c %s "$f")
  else
    al=0; ah="(missing)"; ab=0
  fi
  if [ "$bh" = "$ah" ]; then changed=NO; else changed=YES; fi
  echo -e "$f\t$bl\t$al\t$bh\t$ah\t$changed" >>"$EV/change_table.tsv"
  echo -e "$f\t$ah\t$ab\t$al" >>"$ROLL/_meta/after_files.sha256.tsv"
done

echo "== 关键冻结文件 sha256（P1 不应改变；与 S8/S9 前同值） =="
FROZEN=(
  src/include/replication/tcp_transport.h
  src/include/replication/raft_node.h
  scripts/linux/ci.sh
  scripts/linux/verify_dir1.sh
  scripts/linux/verify_phase6.sh
  scripts/linux/format_baseline.txt
  scripts/linux/check_layers.sh
  scripts/linux/lint_docs.sh
)
{
  for f in "${FROZEN[@]}"; do sha256sum "$f"; done
} | tee "$EV/frozen_files.sha256"

echo "== 行数关键值 =="
{
  wc -l src/replication/raft_node.cpp src/replication/tcp_transport.cpp src/replication/CMakeLists.txt
  wc -l docs/代码阅读地图.md docs/整合/50_P1代码拆分完成报告.md
} | tee "$EV/line_counts.txt"

echo "== raft_node.cpp S8 diff =="
diff -u "$ROLL/files/src/replication/raft_node.cpp" src/replication/raft_node.cpp >"$EV/raft_node.diff" || true
wc -l "$EV/raft_node.diff"
sed -n '1,40p' "$EV/raft_node.diff"

echo "== CMake diff stat =="
diff -u "$ROLL/files/src/replication/CMakeLists.txt" src/replication/CMakeLists.txt >"$EV/cmake.diff" || true
grep -cE "^\+" "$EV/cmake.diff" | sed 's/^/added_lines=/'
grep -cE "^-" "$EV/cmake.diff" | sed 's/^/removed_lines=/'
