#!/usr/bin/env bash
# P1-S0b 最终验证（只读）：基线更新后 format 门禁、基线对账、改动面确认。
# 运行环境：WSL Ubuntu。输出：artifacts/rollback/P1_S0_20261202/_meta/post_format/。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
BASE="artifacts/rollback/P1_S0_20261202"
OUT="$BASE/_meta/post_format"
BASELINE="scripts/linux/format_baseline.txt"

# 1) --files 模式：本次任务的两个文件必须 rc=0
bash scripts/linux/format_check.sh --files src/replication/tcp_transport.cpp src/replication/raft_node.cpp \
  >"$OUT/format_check_files_final.log" 2>&1
echo "format_check_files_final rc=$?" >>"$OUT/format_check_files_final.log"

# 2) ratchet 全量：预期 rc=1，但剩余红文件必须全部是"既有、与本任务无关"的 14 个
bash scripts/linux/format_check.sh >"$OUT/format_check_ratchet_final.log" 2>&1
echo "format_check_ratchet_final rc=$?" >>"$OUT/format_check_ratchet_final.log"

# 3) 当前完整 format 状态（红文件清单 / 基线漂移 / --all 红数）
bash "$BASE/_meta/format_state.sh" >"$OUT/format_state_final.txt" 2>&1

# 4) 基线对账：两条 clean 的 sha 必须等于工作区文件；其余 168 条必须逐字节与备份基线相同
{
  echo "== baseline entries sha check (2 promoted entries)"
  for f in src/replication/raft_node.cpp src/replication/tcp_transport.cpp; do
    want=$(grep -E "^(clean|debt) [0-9a-f]{64} $f$" "$BASELINE" | awk '{print $2}')
    got=$(sha256sum "$f" | awk '{print $1}')
    [ "$want" = "$got" ] && echo "OK $f $got" || echo "FAIL $f want=$want got=$got"
  done
  echo
  echo "== baseline unchanged except the 2 expected lines"
  diff <(grep -v -E 'src/replication/(raft_node|tcp_transport)\.cpp$' "$BASE/files/$BASELINE") \
       <(grep -v -E 'src/replication/(raft_node|tcp_transport)\.cpp$' "$BASELINE") \
    && echo "OK: all other baseline lines byte-identical"
  echo
  echo "== baseline counts"
  echo "debt=$(grep -c '^debt ' "$BASELINE") clean=$(grep -c '^clean ' "$BASELINE") lines=$(wc -l < "$BASELINE")"
  sha256sum "$BASELINE"
} >"$OUT/baseline_verify.txt" 2>&1
echo "baseline_verify rc=$?" >>"$OUT/baseline_verify.txt"

# 5) 改动面：本任务后 src/scripts/test/tools 下只有 3 个文件 mtime 变化（两个 .cpp + 基线）
{
  echo "== files modified after 2026-12-02 00:20:00 under src/scripts/test/tools"
  find src scripts test tools -type f -newermt '2026-12-02 00:20:00' | sort
  echo
  echo "== workspace vs S0 backup (cmp): expected SAME for 4 frozen files, CHANGED for 2 .cpp + format_baseline"
  for f in src/replication/raft_node.cpp src/replication/tcp_transport.cpp \
    scripts/linux/format_baseline.txt src/replication/CMakeLists.txt \
    src/include/replication/raft_node.h src/include/replication/tcp_transport.h; do
    if cmp -s "$BASE/files/$f" "$f"; then
      echo "SAME    $f"
    else
      echo "CHANGED $f"
    fi
  done
  echo
  echo "== backup self-check (all copies must be OK)"
  ( cd "$BASE" && sha256sum -c SHA256SUMS 2>&1 )
} >"$OUT/changed_surface.txt" 2>&1

# 6) format 红文件清单 before/after 对比（证明本任务只从红名单里移除 raft_node.cpp）
{
  echo "== pre-existing ratchet red files BEFORE this task (from pre_format/format_state_before.txt):"
  grep '^RED' "$BASE/_meta/pre_format/format_state_before.txt" | sed -E 's/^RED\[[^]]*\] //'
  echo
  echo "== ratchet red files AFTER this task (from format_state_final.txt):"
  grep '^RED' "$OUT/format_state_final.txt" | sed -E 's/^RED\[[^]]*\] //'
  echo
  echo "== delta (left = pre-only, right = post-only); expected: only raft_node.cpp removed, nothing added"
  diff <(grep '^RED' "$BASE/_meta/pre_format/format_state_before.txt" | sed -E 's/^RED\[[^]]*\] //') \
       <(grep '^RED' "$OUT/format_state_final.txt" | sed -E 's/^RED\[[^]]*\] //') || true
} >"$OUT/red_list_delta.txt" 2>&1

# 7) 行级 diff 统计（换行/对齐变化量；只统计文件体行，排除 ---/+++ 头）
{
  for f in tcp_transport.cpp raft_node.cpp; do
    b="$BASE/files/src/replication/$f"
    a="src/replication/$f"
    added=$(diff -u "$b" "$a" | awk 'substr($0,1,1)=="+" && substr($0,1,3)!="+++"' | wc -l)
    removed=$(diff -u "$b" "$a" | awk 'substr($0,1,1)=="-" && substr($0,1,3)!="---"' | wc -l)
    hunks=$(diff -u "$b" "$a" | grep -c '^@@')
    echo "$f: line_hunks=$hunks added_lines=$added removed_lines=$removed"
    echo "  before: $(wc -l < "$b") lines / $(wc -c < "$b") bytes; after: $(wc -l < "$a") lines / $(wc -c < "$a") bytes"
    echo "  sha256 before: $(sha256sum "$b" | awk '{print $1}')"
    echo "  sha256 after : $(sha256sum "$a" | awk '{print $1}')"
  done
} >"$OUT/format_diff_summary.txt" 2>&1

echo "capture_final: done -> $OUT"
