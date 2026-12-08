#!/usr/bin/env bash
# 在刚导入/安装好的 WSL Ubuntu 里执行：换镜像源 + 装工具链 + 编译 + 跑测试
# 用法（在 WSL 里，root）：
#   bash /root/bustub/scripts/linux/provision_and_build.sh
set -euo pipefail

echo "== 1. 换 apt 镜像源（清华，失败就保持原样）=="
for f in /etc/apt/sources.list /etc/apt/sources.list.d/ubuntu.sources; do
  if [[ -f "$f" ]]; then
    sed -i \
      -e 's|http://archive.ubuntu.com/ubuntu|http://mirrors.tuna.tsinghua.edu.cn/ubuntu|g' \
      -e 's|http://security.ubuntu.com/ubuntu|http://mirrors.tuna.tsinghua.edu.cn/ubuntu|g' \
      -e 's|https://archive.ubuntu.com/ubuntu|https://mirrors.tuna.tsinghua.edu.cn/ubuntu|g' \
      "$f" || true
  fi
done

echo "== 2. 安装工具链 =="
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends build-essential cmake ninja-build git ca-certificates

echo "== 3. 版本确认 =="
cmake --version | head -1
g++ --version | head -1
ninja --version

echo "== 4. 编译 + 单测 + demo =="
cd /root/bustub
bash scripts/linux/build.sh

echo
echo "全部完成。"
