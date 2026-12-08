#!/usr/bin/env bash
# P1-S4 clang-format ratchet 红名单对比：S4 after vs S3 after（应逐项相同，无新增欠账）。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S4_20261202/_meta/evidence"
S3LOG="$REPO/artifacts/rollback/P1_S3_20261202/_meta/evidence/format_ratchet_full.log"
cd "$REPO" || exit 1

extract() {
  # 红名单文件 = "[format] FAILED：..." 之后、"[format] 其中 ..." 之前的逐行文件列表。
  awk '/^\[format\] FAILED：/{inlist=1; next} /^\[format\] /{inlist=0} inlist && /^  /{gsub(/^  /, ""); print}' "$1"
}
extract "$S3LOG" > /tmp/s4_ratchet_s3.txt
extract "$EVID/format_ratchet_full.log" > /tmp/s4_ratchet_s4.txt

{
  echo "== clang-format ratchet 红名单对比（S4 after vs S3 after）=="
  echo "S3 violations: $(wc -l < /tmp/s4_ratchet_s3.txt) 个文件"
  echo "S4 violations: $(wc -l < /tmp/s4_ratchet_s4.txt) 个文件"
  if diff -q /tmp/s4_ratchet_s3.txt /tmp/s4_ratchet_s4.txt > /dev/null; then
    echo "逐项 diff: IDENTICAL"
  else
    echo "逐项 diff: DIFFERENT"
    diff -u /tmp/s4_ratchet_s3.txt /tmp/s4_ratchet_s4.txt || true
  fi
  echo
  echo "S3 摘要：$(grep -E '^\[format\]' "$S3LOG" | tail -2 | head -1)"
  echo "S4 摘要：$(grep -E '^\[format\]' "$EVID/format_ratchet_full.log" | tail -2 | head -1)"
  echo
  cat /tmp/s4_ratchet_s4.txt
} > "$EVID/format_ratchet_compare.txt"
cat "$EVID/format_ratchet_compare.txt"
