#!/usr/bin/env bash
# 方向一 C8：WSL 侧第 4 步验证（对应 lead 任务步骤 4）。
# 只读验证 + 把证据写到 artifacts/ci/dir1_c8/；不改源码/CMake。
set -u
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
A="$ROOT/artifacts/ci/dir1_c8"
cd "$ROOT" || exit 1

{
  echo "date=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  uname -a
  echo "nproc=$(nproc)"
  cmake --version | head -1
  g++ --version | head -1
  python3 --version
  lcov --version | head -1
  valgrind --version
} > "$A/env_linux.txt" 2>&1

# 1) P6 静态门禁
bash scripts/linux/verify_phase6.sh --static-only > "$A/p6_static.log" 2>&1
echo "P6_STATIC_EXIT=$?" >> "$A/p6_static.log"

# 2) P5 动态 e2e（跳过静态门禁）
bash scripts/linux/verify_phase5.sh --no-static > "$A/p5_dynamic.log" 2>&1
echo "P5_DYNAMIC_EXIT=$?" >> "$A/p5_dynamic.log"

# 3) crash_points_test 重复 2 轮（doc33 R-D1-03 flake 口径）
./build-linux/test/crash_points_test --gtest_repeat=2 --gtest_brief=1 \
  > "$A/crash_points_repeat2.log" 2>&1
echo "CRASH_REPEAT2_EXIT=$?" >> "$A/crash_points_repeat2.log"

# 4) 文档 lint
python3 scripts/lint_docs.py > "$A/lint_docs.log" 2>&1
echo "LINT_DOCS_EXIT=$?" >> "$A/lint_docs.log"

echo "ALL_STEP4_DONE"
