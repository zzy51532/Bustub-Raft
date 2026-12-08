#!/usr/bin/env bash
#
# P1-4（docs/整合/40 §P1-4.2）：以**固定版本**安装 clang-format（免 root）。
#
# 背景：本机（Windows/WSL）没有预装 clang-format，历史 CI 的 format 阶段因此 skip；
# P1-4 要求 format 阶段真实执行且版本固定（跨版本输出不同 → 会产生假阳/假阴）。
# 这里固定 **clang-format 19.1.5**：仓库 D7（docs/方案A-整洁度与可观测性实施计划.md）
# 就是用 19.1.5 对复制层做的格式化，用同版本可以把"历史欠账"压到最少。
#
# 做法：从 PyPI 下载官方 manylinux wheel（内含静态 clang-format 二进制），sha256 校验后
# 解包到 $HOME/.local/opt/clang-format-19.1.5/，并 symlink 到 $HOME/.local/bin/clang-format。
# 不写系统目录、不需要 sudo。
#
# 用法：
#   scripts/linux/install_clang_format.sh               # 确保固定版本可用（缺则安装）
#   scripts/linux/install_clang_format.sh --if-missing  # 同上（CI 用；语义相同，兼容旧参数）
#   scripts/linux/install_clang_format.sh --print       # 只打印已发现的固定版本路径
#
# 退出码：0 = 固定版本可用；1 = 下载/解包失败（离线等）；2 = 参数错误。
set -uo pipefail

PINNED_VERSION="19.1.5"
WHEEL_NAME="clang_format-${PINNED_VERSION}-py2.py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl"
WHEEL_URL="https://files.pythonhosted.org/packages/89/45/f90c1d186cd3cedd5f18642b46ff22e1875d140bae50979bfcd001b0ff33/${WHEEL_NAME}"
WHEEL_SHA256="a91ef7774c1b500d27ab7edf548689c6fdfdb63aa1e0dc2fc6549de1e37f7d4a"

OPT_DIR="$HOME/.local/opt/clang-format-${PINNED_VERSION}"
BIN="$OPT_DIR/bin/clang-format"

MODE="install"
case "${1:-}" in
  --if-missing) MODE="install" ;;
  --print) MODE="print" ;;
  -h | --help) sed -n '2,24p' "$0"; exit 0 ;;
  "") ;;
  *) echo "unknown argument: $1" >&2; exit 2 ;;
esac

is_pinned() {
  local candidate="$1"
  [ -n "$candidate" ] && [ -x "$candidate" ] || return 1
  local line
  line=$("$candidate" --version 2>/dev/null | head -1)
  case "$line" in
    *"version ${PINNED_VERSION}"*) return 0 ;;
    *) return 1 ;;
  esac
}

discover_pinned() {
  local candidate
  if [ -n "${CLANG_FORMAT:-}" ] && is_pinned "${CLANG_FORMAT}"; then
    printf '%s\n' "${CLANG_FORMAT}"
    return 0
  fi
  for candidate in clang-format "clang-format-${PINNED_VERSION%.*}" clang-format-15; do
    local path
    path=$(command -v "$candidate" 2>/dev/null || true)
    if [ -n "$path" ] && is_pinned "$path"; then
      printf '%s\n' "$path"
      return 0
    fi
  done
  for candidate in "$HOME/.local/bin/clang-format" "$HOME"/.local/opt/clang-format-*/bin/clang-format; do
    if is_pinned "$candidate"; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done
  return 1
}

if found=$(discover_pinned); then
  echo "[format-install] clang-format ${PINNED_VERSION} 已可用：$found"
  [ "$MODE" = "print" ] && exit 0
  exit 0
fi

if [ "$MODE" = "print" ]; then
  echo "[format-install] 未找到固定版本 clang-format ${PINNED_VERSION}" >&2
  exit 1
fi

echo "[format-install] 未找到 clang-format ${PINNED_VERSION}，开始安装到 $OPT_DIR（免 root）"
mkdir -p "$OPT_DIR/bin" "$HOME/.local/bin" "$HOME/.local/opt/downloads"
WHEEL="$HOME/.local/opt/downloads/$WHEEL_NAME"
if [ ! -f "$WHEEL" ]; then
  if command -v curl >/dev/null 2>&1; then
    curl -fsSL -o "$WHEEL.part" "$WHEEL_URL" || {
      rm -f "$WHEEL.part"
      echo "[format-install] 下载失败：$WHEEL_URL" >&2
      exit 1
    }
  elif command -v wget >/dev/null 2>&1; then
    wget -q -O "$WHEEL.part" "$WHEEL_URL" || {
      rm -f "$WHEEL.part"
      echo "[format-install] 下载失败：$WHEEL_URL" >&2
      exit 1
    }
  else
    echo "[format-install] 需要 curl 或 wget 下载 wheel；也可以手工把 wheel 放到 $WHEEL" >&2
    exit 1
  fi
  mv "$WHEEL.part" "$WHEEL"
fi
printf '%s  %s\n' "$WHEEL_SHA256" "$WHEEL" | sha256sum -c - >/dev/null || {
  echo "[format-install] sha256 校验失败：$WHEEL" >&2
  exit 1
}

EXTRACT_DIR="$OPT_DIR/extract"
rm -rf "$EXTRACT_DIR"
mkdir -p "$EXTRACT_DIR"
if command -v python3 >/dev/null 2>&1; then
  python3 - "$WHEEL" "$EXTRACT_DIR" <<'PY' || exit 1
import sys
import zipfile

with zipfile.ZipFile(sys.argv[1]) as archive:
    archive.extractall(sys.argv[2])
PY
elif command -v unzip >/dev/null 2>&1; then
  unzip -q -o "$WHEEL" -d "$EXTRACT_DIR" || exit 1
else
  echo "[format-install] 需要 python3 或 unzip 解包轮子" >&2
  exit 1
fi

SRC=$(find "$EXTRACT_DIR" -type f -name "clang-format" | head -1)
if [ -z "$SRC" ]; then
  echo "[format-install] wheel 内没有 clang-format 二进制" >&2
  exit 1
fi
install -m 0755 "$SRC" "$BIN" || exit 1
ln -sf "$BIN" "$HOME/.local/bin/clang-format"
"$BIN" --version
echo "[format-install] 完成：$BIN（symlink: $HOME/.local/bin/clang-format）"
