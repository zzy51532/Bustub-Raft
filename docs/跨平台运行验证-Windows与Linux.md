# 跨平台运行验证：Windows + Linux（2026-11-24）

> 目标：确认当前代码在 **Windows** 和 **Linux（WSL2 Ubuntu）** 两端都能构建、启动真实集群、
> 完成写/读/快照/指标等效果，并记录可复现命令与证据。
>
> 结论：**两端都跑通**。
> Windows 侧是手工 3 节点 runtime smoke（构建 + 真进程 + raftctl + metrics）；
> Linux 侧是 N=3 无头 showcase 全剧本（写入、快照、分区、kill -9、追平、SIGTERM）。
> 注意：Windows 的集群/崩溃测试在 CI 里是 POSIX-only 跳过，不代表不能在 Windows 手工运行。

---

## 1. 环境与构建

| 平台 | 工具链 | 构建目录 | 结果 |
|---|---|---|---|
| Windows 11 | MinGW-w64 GCC 13.2 + CMake/Ninja | `build/` | `cmake --build build -j 8` 成功 |
| Linux（WSL2 Ubuntu） | GCC 15.2 + CMake/Ninja | `build-linux/` | 构建成功；全量 CI PASS |

生成的可执行文件：

```text
Windows: build/bin/replicationd.exe、build/bin/raftctl.exe
Linux:   build-linux/bin/replicationd、build-linux/bin/raftctl
```

---

## 2. Windows：3 节点 runtime smoke

### 2.1 一键脚本

新增了可复用脚本 [`scripts/windows/smoke.ps1`](../scripts/windows/smoke.ps1)：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/windows/smoke.ps1
```

脚本行为：

1. 自动选 3 个空闲 Raft 端口 + 3 个 metrics 端口；
2. 启动 3 个真实 `replicationd.exe` 进程（分段 WAL + v2 快照 + KV 状态机）；
3. `raftctl --leader` 等待选主；
4. `raftctl --status`；
5. `raftctl --propose k=v`；
6. `raftctl --query k`；
7. `raftctl --snapshot`；
8. 抓取 leader 的 `/metrics`；
9. 杀进程清理。

### 2.2 实测输出

```text
[win] build=C:\Users\Administrator\Desktop\bustub-master\build
[win] raft ports: 58157,58158,58159
[win] metrics ports: 58160,58161,58162
[win] leader port: 58158
[win] status:
58157 role=0 leader=1 term=2 log=1 commit=0
58158 role=2 leader=1 term=2 log=1 commit=0
58159 role=0 leader=1 term=2 log=1 commit=0
[win] propose: committed index=2
[win] query: query key=k found=1 value=v
[win] snapshot: snapshot index=2 bytes=14
[win] metrics sample:
raft_term{node="1"} 2
raft_role{node="1"} 2
raft_commit_index{node="1"} 2
raft_apply_lag{node="1"} 0
[win] OK
```

### 2.3 证据目录

```text
artifacts/windows-smoke/
  node0/{wal,snap,hard_state.bin,stdout.log,stderr.log}
  node1/...
  node2/...
```

（端口每次随机，因此日志文件名里的端口不固定。）

### 2.4 Windows 的边界

- 脚本用 `Stop-Process -Force` 收尾，**不是 SIGTERM 优雅停机**；优雅停机在 Linux showcase 验证；
- Windows CI 不跑 POSIX-only 集群/崩溃测试（按仓库约定），但手工 3 节点 smoke 证明运行路径可用；
- Windows 构建为 MinGW，`taskset`/CPU 亲和性演示不可用（showcase 会忽略 `--pin-cpus`）。

---

## 3. Linux（WSL2）：N=3 全剧本

### 3.1 命令

```bash
cd /home/administrator/bustub
cmake --build build-linux -j"$(nproc)"
python3 tools/showcase/showcase.py \
  --build-dir build-linux --nodes 3 --scenario \
  --artifacts artifacts/showcase-crosslinux \
  --data-root artifacts/showcase-crosslinux/data
```

### 3.2 实测输出

```text
[scenario] ACK 40/40 条，用时 411 ms，log=41
[scenario] snapshot_index=41，WAL base=41，GC 次数=1，段数 2→{0: 1, 1: 1, 2: 1}
[scenario] 真实历史 23 ops → 线性一致✓；负例自检 正确拒绝✓
[scenario] 隔离 node1 → 当前 leader=node0，分区期间写入成功
[scenario] 隔离 node0 → 当前 leader=node2，分区期间写入成功
[scenario] kill node2 → 新 leader node1 用时 554 ms，node2 追平 201.9 ms
[scenario] query k0 → query key=k0 found=1 value=v0（2 ms）
[scenario] 所有节点 SIGTERM 退出 graceful = True
```

> `log=41` / `snapshot_index=41` 比写入 40 条多 1，是 leader no-op 占了一个下标（正常行为）。

### 3.3 证据

```text
artifacts/showcase-crosslinux/report.md
artifacts/showcase-crosslinux/report.json
```

报告包含每个节点的 role/term/log/commit、WAL/快照指标、动作时间线、线性一致检查和结论。

---

## 4. 两端对照

| 项目 | Windows | Linux（WSL2） |
|---|---|---|
| 构建 | 成功 | 成功 |
| 3 节点启动 | 成功（3 个 `replicationd.exe`） | 成功（3 个 `replicationd`） |
| 选主 | 成功（leader role=2） | 成功 |
| 写入/查询 | `k=v` 提交、`query found=1 value=v` | 40/40 ACK、查询 `k0=v0` |
| 快照 | `snapshot index=2 bytes=14` | snapshot=41、WAL GC |
| 网络分区 | 手工 smoke 未覆盖 | 两轮隔离/恢复 |
| kill -9/追平 | 未覆盖（脚本用 Stop-Process） | 554 ms 重选、201.9 ms 追平 |
| 优雅停机 | 未覆盖 | SIGTERM graceful=True |
| 指标 | `/metrics` 抓到 role/commit/apply_lag | showcase 轮询 metrics 生成报告 |
| 自动化 CI | 不跑 POSIX-only 集群测试 | 全量 CI 14 阶段 PASS |

**结论**：Windows 可用于开发/单机/手工 3 节点演示；Linux 是完整验证/CI 的主平台。
两端共用同一套 `src/replication` 代码和协议，Windows 上跑通说明跨平台兼容性成立。

---

## 5. 复现命令速查

```powershell
# Windows
cmake --build build -j 8
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/windows/smoke.ps1
```

```bash
# Linux / WSL2
cmake --build build-linux -j"$(nproc)"
python3 tools/showcase/showcase.py --build-dir build-linux --nodes 3 --scenario
# 或快速 CI（构建/单测/分层/文档/在线备份/压测）
bash scripts/linux/ci.sh --quick
```

---

## 6. 已知限制（与运行平台相关）

- Windows 没有 `taskset`，CPU 亲和性演示只在 Linux 有效；
- Windows 的 SIGTERM/信号语义与 POSIX 不同，优雅停机/崩溃矩阵按 POSIX 验证；
- Windows 防火墙/杀毒软件可能拦截本地监听端口，首次运行需允许；
- Windows 构建目录 `build/` 约 3.9GB，含第三方构建产物，不要提交。
