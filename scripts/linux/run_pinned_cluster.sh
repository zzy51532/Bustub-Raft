#!/usr/bin/env bash
#
# 分布式剧本 + CPU 绑定：N 个节点分别独占一个物理核（尽量避开超线程兄弟），
# 然后跑完整剧本（写/快照/一致性检查/分区/kill leader/停机）并生成报告。
#
#   bash scripts/linux/run_pinned_cluster.sh                    # 默认 3 节点
#   bash scripts/linux/run_pinned_cluster.sh --nodes 5          # 5 节点
#   bash scripts/linux/run_pinned_cluster.sh --nodes 5 --write-count 200
#
# 为什么有用：把进程固定到不同物理核后，"选主/复制/分区"的测试不再受调度器把多个节点
# 塞到同一颗核上造成的时序抖动影响；仍然共享内存/磁盘/网卡（不是真多机）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

BUILD_DIR="${BUILD_DIR:-build-linux}"
CPUS="$(nproc)"
NODES=3
ARTIFACTS="artifacts/showcase"
ARGS=("$@")
for ((i = 0; i < ${#ARGS[@]}; i++)); do
  if [[ "${ARGS[$i]}" == "--nodes" && $((i + 1)) -lt ${#ARGS[@]} ]]; then
    NODES="${ARGS[$((i + 1))]}"
  fi
  if [[ "${ARGS[$i]}" == "--artifacts" && $((i + 1)) -lt ${#ARGS[@]} ]]; then
    ARTIFACTS="${ARGS[$((i + 1))]}"
  fi
done

if ! command -v taskset >/dev/null 2>&1; then
  echo "[pinned] 需要 util-linux 的 taskset" >&2
  exit 2
fi
if (( CPUS < NODES )); then
  echo "[pinned] 警告：nproc=$CPUS < nodes=$NODES，--pin-cpus 会被忽略（节点仍会运行）" >&2
fi

echo "[pinned] nproc=$CPUS，nodes=$NODES；CPU/物理核映射："
lscpu -p=CPU,CORE,SOCKET 2>/dev/null | grep -v '^#' | head -"$NODES" || true

bash scripts/linux/showcase.sh --scenario --pin-cpus "$@"
REPORT="$ARTIFACTS/report.md"
if [[ -f "$REPORT" ]]; then
  echo "[pinned] CPU 绑定证据（来自 $REPORT）："
  sed -n '/## 1.5 CPU 绑定/,/^## 2\./p' "$REPORT" | head -"$((NODES + 6))"
fi
