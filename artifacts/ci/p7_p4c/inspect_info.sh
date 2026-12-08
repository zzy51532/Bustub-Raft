#!/usr/bin/env bash
set -uo pipefail
f=/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/p7_p4c/base50_src_combined.info
echo "size: $(stat -c %s "$f")"
echo "lines: $(wc -l < "$f")"
echo "records by prefix:"
cut -d: -f1 "$f" | sort | uniq -c | sort -rn | head -20
echo "--- sample"
sed -n '1,10p' "$f"
