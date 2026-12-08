#!/usr/bin/env bash
#
# P2-3 S0/S1 一键回滚（2026-12-02）
#
# 用法：
#   bash artifacts/rollback/P2_3_S0_20261202/_meta/rollback.sh            # 演练：只打印将做什么
#   bash artifacts/rollback/P2_3_S0_20261202/_meta/rollback.sh --yes      # 实际回滚（恢复 3 个 pre 文件 + 删除 3 个新增文件）
#   bash artifacts/rollback/P2_3_S0_20261202/_meta/rollback.sh --yes --rebuild
#   bash artifacts/rollback/P2_3_S0_20261202/_meta/rollback.sh --yes --restore-shared-baselines
#
# 默认不恢复 scripts/linux/format_baseline.txt：它在 09:45 后被并行 P2-5b 更新（debt 81→74），
# 回滚 P2-3 不应当抹掉 P2-5b 的成果；确需整树回到 P2-3 开工状态时才加
# --restore-shared-baselines（同时恢复 format_baseline 与 code_shape_baseline）。
#
# 前置：仓库无 git，回滚完全依赖本批 artifacts/rollback/P2_3_S0_20261202/ 副本。
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
B="$(cd "$HERE/.." && pwd)"
ROOT="$(cd "$B/../../.." && pwd)"

AUTO=0
REBUILD=0
SHARED=0
for arg in "$@"; do
  case "$arg" in
    --yes) AUTO=1 ;;
    --rebuild) REBUILD=1 ;;
    --restore-shared-baselines) SHARED=1 ;;
    -h | --help) sed -n '2,20p' "$0"; exit 0 ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

RESTORE_FILES=(
  "src/replication/CMakeLists.txt"
  "scripts/linux/ci.sh"
  "test/CMakeLists.txt"
)
NEW_FILES=(
  "src/include/replication/status.h"
  "src/replication/status.cpp"
  "test/replica/status_test.cpp"
)
SHARED_FILES=(
  "scripts/linux/format_baseline.txt"
  "scripts/readability/code_shape_baseline.json"
)

echo "[rollback] 仓库根 : $ROOT"
echo "[rollback] 基线目录: $B"
echo "[rollback] 将恢复 ${#RESTORE_FILES[@]} 个文件（用 files/ 逐字节覆盖）："
printf '  - %s\n' "${RESTORE_FILES[@]}"
echo "[rollback] 将删除 ${#NEW_FILES[@]} 个本批新增文件："
printf '  - %s\n' "${NEW_FILES[@]}"
if [ "$SHARED" -eq 1 ]; then
  echo "[rollback] 额外恢复共享基线文件（会覆盖并行 P2-5b 的 format baseline 更新）："
  printf '  - %s\n' "${SHARED_FILES[@]}"
fi
if [ "$AUTO" -ne 1 ]; then
  echo "[rollback] 演练模式：未做任何修改。确认后加 --yes 执行。"
  exit 0
fi

echo "[rollback] ① 校验基线副本 sha256…"
(cd "$B" && sha256sum -c SHA256SUMS) || {
  echo "[rollback] FAILED：基线副本损坏，中止" >&2
  exit 1
}

cd "$ROOT" || exit 1

echo "[rollback] ② 恢复改动前文件…"
for rel in "${RESTORE_FILES[@]}"; do
  cp -p "$B/files/$rel" "$ROOT/$rel" || {
    echo "[rollback] FAILED：恢复 $rel 失败" >&2
    exit 1
  }
  echo "  restored $rel"
done
if [ "$SHARED" -eq 1 ]; then
  for rel in "${SHARED_FILES[@]}"; do
    cp -p "$B/files/$rel" "$ROOT/$rel" && echo "  restored $rel"
  done
fi

echo "[rollback] ③ 删除本批新增文件…"
for rel in "${NEW_FILES[@]}"; do
  if [ -e "$ROOT/$rel" ]; then
    rm -f "$ROOT/$rel" && echo "  removed $rel"
  else
    echo "  skip (absent) $rel"
  fi
done

echo "[rollback] ④ 核对恢复后的 sha256（应对齐 FILELIST.tsv 的 pre/changed-前 值）…"
check() {
  local rel="$1" expect="$2"
  local actual
  actual="$(sha256sum "$ROOT/$rel" | awk '{print $1}')"
  if [ "$actual" = "$expect" ]; then
    echo "  OK   $rel"
  else
    echo "  WARN $rel sha256=$actual（期望 $expect）" >&2
  fi
}
check "src/replication/CMakeLists.txt" "c704cb8c3c6d4d07633a551b47ebd1fe57b3a3b0b16063b93fbf1cf961b56677"
check "scripts/linux/ci.sh" "7db0ad1c349cbbcb2cefbb85b0893afa41b59ebd2953a8512512e5da30089d58"
check "test/CMakeLists.txt" "f6f0ec08d767911d9700358a2773c0c4e8a40bc384daa69907aa5f3a1246ae4b"
for rel in "${NEW_FILES[@]}"; do
  [ -e "$ROOT/$rel" ] && echo "  WARN 仍存在新增文件 $rel" >&2
done

if [ "$REBUILD" -eq 1 ]; then
  echo "[rollback] ⑤ 重建（build-linux，热构建；仅重建 replicationd 以确认 CMake 源列表恢复）…"
  cmake -S "$ROOT" -B "$ROOT/build-linux" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null 2>&1 &&
    cmake --build "$ROOT/build-linux" -j"$(nproc)" --target replicationd
fi

echo "[rollback] 完成。建议复核："
echo "  bash scripts/linux/verify_dir1.sh --static-only"
echo "  bash scripts/linux/verify_phase6.sh --static-only"
