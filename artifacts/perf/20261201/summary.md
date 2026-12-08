# 性能基准报告（最小可信数字 · P1-0）

- 生成时间：2026-12-01T17:07:16+08:00
- 复现命令：`scripts/bench/perf_bench.py --phase all --concurrency 1 --count 600 --warmup 100 --repeats 3 --throughput-concurrency 16 --throughput-count 250 --throughput-repeats 1 --snapshot-repeats 0 --out-dir artifacts/perf/20261201`
- 阶段：`all`；输出：`/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/perf/20261201`
- 判定：**PASS**

> 本报告只含 1 个主数字（RTO）与 1 组证据数字（C=1 p50/p99）；吞吐/快照安装只进 artifacts，不进 README/网页/简历等对外材料。数字来自单机 3 进程 loopback + WSL2 + ext4 + 单 Raft 组，不代表跨机/多组/生产。

## 0. 结论（TL;DR）

- **kill -9 leader → 新 leader 首次成功 ACK**：3 次 630.95 / 507.22 / 667.22 ms（中位 **630.95 ms**，范围 507.22–667.22 ms），硬门禁 ≤900 ms：全部通过。
- **C=1 写延迟**：p50 中位 **8.65 ms**、p99 中位 **9.51 ms**；p50 3 次波动 **0.37%**（阈值 <20%），p99 波动 19.10%（阈值 <20%）。
- **8.7 ms 可分解**：服务端 propose 均值 8.56 ms ≈ leader WAL append 2.44 ms + follower 复制 RPC 合计 5.03 ms + 组提交窗口 0.50 ms + apply/收尾 1.09 ms；客户端 p50 与 service 端偏差 1.00%。
- **C=16 吞吐**：中位 270.3 ops/s（仅存档，不进对外材料）。

## 1. 验收检查（A1–A10）

| # | 检查项 | 阈值 | 实测 | 判定 |
|---|---|---|---|---|
| A1 | C=1 写延迟 p50 波动 | <20% | 0.37%（8.62, 8.65, 8.66 ms） | PASS |
| A2 | C=1 写延迟 p99 波动 | <20% | 19.10%（9.51, 9.38, 11.20 ms） | PASS |
| A4 | kill -9 leader 恢复写入（每次） | <=900 ms | 3/3 次：630.95, 507.22, 667.22 ms | PASS |
| A5 | RTO 中位目标 | <=700 ms | 630.95 ms | PASS |
| A6 | 写延迟目标（p50<=10ms, p99<=20ms） | p50<=10 / p99<=20 ms | p50=8.65 / p99=9.51 ms | PASS |
| A7 | 8.7 ms 可分解（metrics 齐备 + 客户端/服务端偏差） | <10% 偏差 | propose=8.56 ms, wal_append=2.44 ms, rpc=2.52 ms, 偏差=1.00% | PASS |
| A8 | C=16 吞吐（仅存档，不对外） | >=200 ops/s（软） | 中位 270.3 ops/s（1 次） | PASS |
| A10 | 无异常轮 / 异常可解释 | suspect=0 | 0 轮 | PASS |

> RTO 的“3 次波动 <20%”在物理上不适用：`election_timeout` 300 ms 随机区间 + `id×47` 偏置（`src/replication/raft_node.cpp` ResetElectionDeadline）导致理论极差可达 2×，因此 A4 用绝对上界 + 分解解释（48c §8.1 的有依据例外）。

## 2. RTO：kill -9 leader → 新 leader 首次成功 ACK

| 次数 | 被杀节点 | 新 leader 观测 ms | 首次写 ACK ms | 探针启动开销 ms | 重启追平 ms | term | suspect |
|---:|---:|---:|---:|---:|---:|---:|---|
| 1 | node0 | 618.02 | 630.95 | 14.23 | 73.27 | 3 | no |
| 2 | node1 | 495.28 | 507.22 | 16.59 | 73.47 | 4 | no |
| 3 | node0 | 655.06 | 667.22 | 13.88 | 74.66 | 5 | no |

中位 630.95 ms，范围 507.22–667.22 ms。口径 = `SIGKILL` 时刻 → 新 leader 首次成功 ACK 一条新写；探针 `raftctl` 进程启动 ~15 ms 已计入并单列。

RTO 上界：`election_timeout` 300 ms → 随机 [300, 600) ms + node_id×47 ms 偏置 + 投票往返 + no-op 提交 + 首写 fsync ≈ 700–800 ms；本次实测均在上界内。

## 3. 写延迟（C=1，单客户端串行，taskset 绑核）

| 模式 | 并发 | 轮次 | ACK 数 | p50 ms | p90 ms | p99 ms | max ms | 吞吐 ops/s | 服务端 propose 均值 ms | 偏差 % | stall | loadavg(after) | suspect |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---|
| latency | 1 | 1 | 700 | 8.62 | 8.96 | 9.51 | 16.45 | 115.7 | 8.55 | 0.86 | 0 | [0.65, 0.58, 0.25] | no |
| latency | 1 | 2 | 700 | 8.65 | 8.91 | 9.38 | 10.03 | 115.7 | 8.56 | 1.00 | 0 | [0.76, 0.6, 0.26] | no |
| latency | 1 | 3 | 700 | 8.66 | 9.05 | 11.20 | 14.15 | 114.8 | 8.59 | 0.71 | 0 | [0.73, 0.6, 0.26] | no |

C=1 p50 波动 **0.37%**（阈值 <20%），p99 波动 19.10%（阈值 <20%）。延迟 = 客户端相邻 ACK 间隔（含 RPC 往返），p99 以客户端计时为准；服务端 histogram 桶较粗，仅交叉校验。

## 4. 吞吐（C=16，压力上限口径 · 仅存档，不对外）

| 并发 | 轮次 | ACK 数 | 窗口内 ops | 吞吐 ops/s | p50 ms | p99 ms | 服务端 propose 均值 ms | suspect |
|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 16 | 1 | 5600 | 3994 | 270.3 | 59.06 | 65.77 | 59.13 | no |

> 吞吐数字只进 artifacts（48c §0.4：离开条件容易被误读），不进 README/网页/简历；单组 Raft 下 C=16 为过订阅压力上限，吞吐受“分段 WAL 每条一次 fsync”限制。

## 5. 为什么是 8.7 ms（指标分解）

| 组成 | 实测 | 说明 |
|---|---:|---|
| 组提交窗口（常量） | 0.50 ms | `src/replication/wal_writer.cpp:29` kGroupCommitWindowUs=500 |
| leader WAL append（含窗口 + fsync） | 2.44 ms | `raft_wal_append_seconds` 均值 |
| follower 复制 RPC 合计 | 5.03 ms | `raft_rpc_latency_seconds{type=append_entries}` 2.52 ms × 2.00 次/条（2 个 follower 串行发送） |
| apply/收尾（残差） | 1.09 ms | propose 减去前两项 |
| 服务端 propose 总计 | 8.56 ms | `raft_propose_latency_seconds` 均值 |
| 客户端 p50 | 8.65 ms | 客户端计时（含 RPC 往返） |

偏差 1.00%（<10% 视为交叉校验通过）。每条提案 leader + 2 follower 各一次 fsync（`src/replication/wal_log.cpp` 每条一次 fsync），组提交只合并 write 不合并 fsync —— 这是 8.7 ms 与 ~269 ops/s 的根因。

## 6. 快照安装（仅存档，不对外主数字）

（未运行 snapshot 阶段）

## 7. 环境、口径与边界

| 项 | 值 |
|---|---|
| 硬件/OS | 13th Gen Intel(R) Core(TM) i5-13490F / 16 vCPU / 6.18.40.1-microsoft-standard-WSL2 / Ubuntu 26.04.1 LTS |
| 虚拟化 | WSL2=是；3 节点同机 127.0.0.1（loopback） |
| 数据盘 | ext4 /dev/sdd（`/home/administrator/bustub-perf`，非 tmpfs/drvfs） |
| 构建 | `/mnt/c/Users/Administrator/Desktop/bustub-master/build-linux`；replicationd mtime 2026-12-01T16:13:03+08:00；源码最新 2026-12-01T15:24:15+08:00；过期=False |
| 绑核 | 节点 [0, 2, 4]，客户端 [6, 8, 10, 12, 14, 7, 9, 11, 13, 15, 1, 3, 5]（taskset；lscpu） |
| 集群参数 | N=3、kv 状态机、segment 1048576 B、election_timeout 300 ms、heartbeat 50 ms、静态成员、单 Raft 组 |
| 端口 | raft [19301, 19302, 19303]，metrics [19401, 19402, 19403]（避开 demo 端口） |
| fsync 微基准 | p50 0.92 ms / p99 2.02 ms（100 次，ext4） |
| loadavg | 跑前 [0.58, 0.56, 0.24] |

**边界（必须与数字一起引用）**：单机 3 进程 loopback、WSL2 + ext4、单 Raft 组、静态成员、无故障注入（failover 除外）、非生产硬件；写延迟受 fsync 支配，RTO 受 election_timeout 支配；不代表跨机、多组、生产负载。

## 8. 异常轮（suspect）与证据

无 suspect 轮（stall=0、loadavg 正常、客户端无超时、leader 未漂移）。

## 9. 原始数据与复现

- `/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/perf/20261201/raw.json`：完整 JSON（env/config/latency/failover/snapshot/verdict）
- `/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/perf/20261201/env.txt`：环境快照
- `/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/perf/20261201/logs/`：每个节点/客户端原始日志；`/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/perf/20261201/raw/`：逐 ACK 时间戳 CSV

```bash
python3 scripts/bench/perf_bench.py --phase all --repeats 3 \
  --out-dir artifacts/perf/$(date +%Y%m%d)
```
