# BusTub 复制层演示报告

- 生成时间：2026-11-24 16:16:30
- 构建目录：`/home/administrator/bustub/build-linux`
- 数据目录：`/home/administrator/bustub/artifacts/showcase-crosslinux/data`
- 配置：3 节点、KV 状态机、WAL 段 1024 B、快照间隔 1000 ms

## 1. 最终集群状态

| 节点 | 角色 | term | log | commit | applied | snapshot | WAL base | GC 次数 | WAL 字节 | WAL 段 | fsync 次数 | persist_errors |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| node0 | FOLLOWER | 4 | 57 | 57 | 57 | 57 | 57 | 3 | 48 | 1 | 58 | 0 |
| node1 | LEADER | 4 | 57 | 57 | 57 | 57 | 57 | 3 | 1029 | 1 | 61 | 0 |
| node2 | FOLLOWER | 4 | 57 | 57 | 57 | 57 | 57 | 0 | 20 | 1 | 1 | 0 |

- leader：node1，max_log=57，min_commit=57

## 2. 场景与观测

| 时间 | 动作 | 结果 |
|---|---|---|
| 16:16:26 | cluster | 3 节点启动就绪=True，用时 512 ms |
| 16:16:26 | start_cluster | 集群就绪=True |
| 16:16:27 | write | ACK 40/40 条，用时 411 ms，log=41 |
| 16:16:27 | snapshot | snapshot_index=41，WAL base=41，GC 次数=1，段数 2→{0: 1, 1: 1, 2: 1} |
| 16:16:27 | linearizability | 真实历史 23 ops → 线性一致✓；负例自检 正确拒绝✓ |
| 16:16:27 | network | isolate node1（与所有节点双向丢包），用时 2 ms |
| 16:16:27 | isolate | 隔离 node1（原 leader=node0）→ 当前 leader=node0，分区期间写入成功；点“恢复网络”清除故障 |
| 16:16:27 | heal | 清除网络故障；收敛=True；healed: 6 rpc ok, 0 failed, dropped_total=1 |
| 16:16:27 | network | isolate node0（与所有节点双向丢包），用时 1 ms |
| 16:16:28 | isolate | 隔离 node0（原 leader=node0）→ 当前 leader=node2，分区期间写入成功；点“恢复网络”清除故障 |
| 16:16:28 | heal | 清除网络故障；收敛=True；healed: 6 rpc ok, 0 failed, dropped_total=11 |
| 16:16:28 | kill -9 | kill leader node2 (pid 471) |
| 16:16:29 | kill_leader | kill node2 → 新 leader node1 用时 554 ms，node2 追平 201.9 ms |
| 16:16:29 | query | query k0 → query key=k0 found=1 value=v0（2 ms） |
| 16:16:30 | halt | SIGTERM 全部节点，退出码 {'0': 0, '1': 0, '2': 0} |
| 16:16:30 | halt | 所有节点 SIGTERM 退出 |

## 3. 证据怎么读（每行对应一个真实功能）

| 观测 | 说明 | 对应的实现 |
|---|---|---|
| 启动就绪 | 3 个进程从空盘恢复、完成选举的时间 | `RecoverFromWal` + `StartElection`（两阶段 PreVote） |
| ACK N/N | 客户端拿到成功的条数；每一条都经过 fsync-before-ACK 与多数派提交 | `Propose` → `WalWriter` → `Apply` → `AdvanceCommitLocked` |
| snapshot_index / GC 次数 / 段数 | 自动快照把状态机序列化落盘，随后回收 WAL 整段 | `TakeSnapshot` → `SnapshotStore::Save` → `CompactWal` → `TruncateBefore` |
| kill -9 leader 后的新 leader | 崩溃后重新选主；重启节点追平日志 | `RaftLoop` + `StartElection` + `ReplicateOnce` |
| 线性一致读 k0 = v0 | leader 上的线性一致读（ReadIndex 简化版） | `Query` + `StateMachine::Query` |
| 一致性检查 | 并发写/读 k0 的历史 + 一个不可能成立的负例，交给 C++ `CheckLinearizable` 判定 | `linearizability.h`（单寄存器回溯检查器） |
| 隔离 follower / 隔离 leader | 双向丢包后：少数派是否影响写、leader 被隔离后是否重选、恢复后是否收敛 | `TcpTransport::SetNetworkFaults` + `ShouldDrop` + `RaftLoop`/`CheckQuorum` |
| SIGTERM 退出码 | 停机时先停 Raft/连接，再排空组提交，退出码 0 | `Shutdown` → `StopRaft` → `Stop` → `WalWriter::Stop` |

> 边界：这是单机演示环境（3 进程）；ReadIndex 为简化版、没有成员变更/mTLS；
> 数字只代表本次运行，受机器负载影响，报告里保留了动作时间与指标原值便于复核。

## 4. 如何复现

```bash
bash scripts/linux/showcase.sh --scenario
```

实时控制台：

```bash
bash scripts/linux/showcase.sh
```

然后在浏览器打开脚本打印的地址，可点击：写 N 条 / kill leader / 重启节点 / 观察快照 / 线性一致读 / 一致性检查 / 隔离 follower / 隔离 leader / 恢复网络 / 导出报告。
