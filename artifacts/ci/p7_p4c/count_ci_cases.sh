#!/usr/bin/env bash
set -uo pipefail
cd /mnt/c/Users/Administrator/Desktop/bustub-master || exit 1
TARGETS=$(sed -n 's/^TARGETS=(\(.*\))$/\1/p' scripts/linux/ci.sh)
new4="archive_coordinator_test wal_timeline_test s3_internal_test s3_sigv4_test"
total=0
total50=0
for t in $TARGETS; do
  n=$(./build-linux/test/"$t" --gtest_list_tests 2>/dev/null | grep -cE "^  ")
  total=$((total + n))
  case " $new4 " in
    *" $t "*) ;;
    *) total50=$((total50 + n)) ;;
  esac
done
echo "TARGETS=$(echo "$TARGETS" | wc -w) total_cases=$total legacy50_cases=$total50"
