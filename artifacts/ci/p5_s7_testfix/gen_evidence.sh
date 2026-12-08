#!/usr/bin/env bash
# 生成证据补丁 + 生产代码零漂移审计（相对 S7 最终源码清单）。
set -uo pipefail
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/ci/p5_s7_testfix"
BK="/c/Users/Administrator/AppData/Local/Temp/p5_wintest_backup"
S7="$ROOT/artifacts/ci/p5_s7/source_manifest_final.sha256"
NOW="$ART/source_manifest_postfix.sha256"
mkdir -p "$ART/patches"
cd "$ROOT" || exit 1

echo "== 1. patches vs pre-fix backup =="
diff -u "$BK/replica_app_test.cpp.orig" test/replica/replica_app_test.cpp >"$ART/patches/replica_app_test.patch"
echo "replica_app_test.patch lines=$(wc -l <"$ART/patches/replica_app_test.patch")"
diff -u "$BK/s4_lifecycle_regression_test.cpp.orig" test/replica/s4_lifecycle_regression_test.cpp >"$ART/patches/s4_lifecycle_regression_test.patch"
echo "s4_lifecycle_regression_test.patch lines=$(wc -l <"$ART/patches/s4_lifecycle_regression_test.patch")"

echo
echo "== 2. 生产代码/构建脚本零漂移（相对 S7 source_manifest_final.sha256）=="
# 生产范围：src/** + tools/** + CMakeLists.txt（根） + scripts/linux/ci.sh；本目录约定里 test/** 属测试层。
diff <(grep -E '  (src/|tools/|CMakeLists\.txt$|scripts/linux/ci\.sh$)' "$S7" | LC_ALL=C sort) \
     <(grep -E '  (src/|tools/|CMakeLists\.txt$|scripts/linux/ci\.sh$)' "$NOW" | LC_ALL=C sort) \
  >"$ART/production_manifest_diff.txt"
prod_diff_rc=$?
echo "production_diff_exit=$prod_diff_rc (0 = 生产代码/根 CMake/ci.sh 逐字节未变)"
echo "production_diff_lines=$(wc -l <"$ART/production_manifest_diff.txt")"
cat "$ART/production_manifest_diff.txt"

echo
echo "== 3. 全清单变化分类（相对 S7）=="
{
  echo "# 相对 S7 source_manifest_final.sha256 的变化分类"
  echo "# postfix manifest: $(sha256sum "$NOW" | cut -d' ' -f1)  files=$(wc -l <"$NOW")"
  echo "# S7 final manifest: $(sha256sum "$S7" | cut -d' ' -f1)  files=$(wc -l <"$S7")"
  echo
  echo "## changed（内容变化）"
  # 同路径哈希不同：直接 diff，'<' 为 S7 侧、'>' 为当前侧，按路径配对。
  diff "$S7" "$NOW" | grep -E '^[<>]' | awk '{print $3}' | sort | uniq -d | while read -r p; do
    echo "- $p"
    echo "    S7:  $(grep -F "  $p" "$S7" | awk '{print $1}')"
    echo "    now: $(grep -F "  $p" "$NOW" | awk '{print $1}')"
  done
  echo
  echo "## added（相对 S7 新增）"
  diff "$S7" "$NOW" | grep -E '^>' | awk '{print $3}' > /tmp/p5_added_paths.txt
  comm -23 <(sort -u /tmp/p5_added_paths.txt) <(awk '{print $3}' "$S7" | LC_ALL=C sort -u) | sed 's/^/- /'
  echo
  echo "## removed（相对 S7 缺失）"
  comm -13 <(awk '{print $3}' "$S7" | LC_ALL=C sort -u) <(awk '{print $3}' "$NOW" | LC_ALL=C sort -u) | sed 's/^/- /'
} >"$ART/manifest_change_classification.md"
cat "$ART/manifest_change_classification.md"
