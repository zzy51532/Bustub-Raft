#!/usr/bin/env bash
# 在 WSL 内安装指定 clang-format 版本（PyPI manylinux wheel 解包，免 root）。
# 用法：install_cf.sh <version> [<wheel-url> <sha256>]
set -euo pipefail
VER=${1:?version}
CF_HOME=$HOME/.local/opt/clang-format-$VER
BIN=$CF_HOME/bin/clang-format
if [ -x "$BIN" ]; then
  echo "already installed: $("$BIN" --version)"
  exit 0
fi
URL=${2:?wheel url}
SHA=${3:?sha256}
mkdir -p "$HOME/toolchains/wheels"
WHEEL="$HOME/toolchains/wheels/clang_format-$VER.whl"
if [ ! -f "$WHEEL" ]; then
  curl -fsSL -o "$WHEEL" "$URL"
fi
echo "$SHA  $WHEEL" | sha256sum -c -
rm -rf "$HOME/toolchains/wheels/cf-$VER"
mkdir -p "$HOME/toolchains/wheels/cf-$VER"
python3 -c "import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])" "$WHEEL" "$HOME/toolchains/wheels/cf-$VER"
SRC=$(find "$HOME/toolchains/wheels/cf-$VER" -type f -name "clang-format" | head -1)
[ -n "$SRC" ] || { echo "clang-format binary not found in wheel" >&2; exit 1; }
mkdir -p "$CF_HOME/bin"
install -m 0755 "$SRC" "$BIN"
"$BIN" --version
