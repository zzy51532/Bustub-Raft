#!/usr/bin/env bash
# 生成修复后的 585 文件源码清单（与 S7 artifacts/ci/p5_s7/source_manifest_final.sha256 同一条 find 规则），
# 并与 S7 最终清单 diff，证明只有 2 个测试文件变化、生产代码零漂移。
set -uo pipefail
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/ci/p5_s7_testfix"
cd "$ROOT" || exit 1
find src test tools scripts CMakeLists.txt -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.c' \
  -o -name '*.sh' -o -name '*.py' -o -name 'CMakeLists.txt' \) -print0 |
  LC_ALL=C sort -z | xargs -0 sha256sum >"$ART/source_manifest_postfix.sha256"
echo "postfix_files=$(wc -l <"$ART/source_manifest_postfix.sha256")"
echo "s7_final_manifest_sha=$(sha256sum "$ROOT/artifacts/ci/p5_s7/source_manifest_final.sha256" | cut -d' ' -f1)"
echo "postfix_manifest_sha=$(sha256sum "$ART/source_manifest_postfix.sha256" | cut -d' ' -f1)"
echo "== diff vs S7 final manifest =="
diff "$ROOT/artifacts/ci/p5_s7/source_manifest_final.sha256" "$ART/source_manifest_postfix.sha256" >"$ART/manifest_diff_vs_s7.txt"
echo "diff_exit=$? changed_manifest_lines=$(wc -l <"$ART/manifest_diff_vs_s7.txt")"
cat "$ART/manifest_diff_vs_s7.txt"
