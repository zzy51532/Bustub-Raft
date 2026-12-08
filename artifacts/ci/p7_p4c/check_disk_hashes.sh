#!/usr/bin/env bash
# List all disk_format.sha256 entries whose current sha256 differs from the (current) baseline.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
while read -r hash path; do
  case "$hash" in \#*|"") continue;; esac
  actual=$(sha256sum "$path" 2>/dev/null | awk '{print $1}')
  if [ "$actual" != "$hash" ]; then
    echo "MISMATCH $path"
    echo "  base:   $hash"
    echo "  actual: ${actual:-<missing>}"
  fi
done <artifacts/ci/p5_s1_baseline/disk_format.sha256
