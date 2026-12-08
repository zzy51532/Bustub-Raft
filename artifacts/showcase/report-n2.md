# BusTub 复制层演示报告

- 生成时间：2026-11-19 11:52:11
- 构建目录：`/home/administrator/bustub/build-linux`
- 数据目录：`/home/administrator/bustub/artifacts/showcase-n2`
- 配置：2 节点、KV 状态机、WAL 段 1024 B、快照间隔 800 ms

## 1. 最终集群状态

| 节点 | 角色 | term | log | commit | applied | snapshot | WAL base | GC 次数 | WAL 字节 | WAL 段 | fsync 次数 | persist_errors |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| node0 | LEADER | 3 | 52 | 40 | 40 | 40 | 40 | 0 | 852 | 1 | 0 | 0 |
| node1 | FOLLOWER | 3 | 52 | 51 | 51 | 40 | 40 | 1 | 852 | 1 | 54 | 0 |

- leader：node0，max_log=52，min_commit=40

## 2. 场景与观测

| 时间 | 动作 | 结果 |
|---|---|---|
| 11:52:09 | cluster | 2 节点启动就绪=True，用时 812 ms |
| 11:52:09 | start_cluster | 集群就绪=True |
| 11:52:09 | write | ACK 40/40 条，用时 304 ms，log=40 |
| 11:52:10 | snapshot | snapshot_index=40，WAL base=40，GC 次数=1，段数 2→{0: 1, 1: 1} |
| 11:52:10 | linearizability | 真实历史 23 ops → 线性一致✓；负例自检 正确拒绝✓ |
| 11:52:10 | kill -9 | kill leader node0 (pid 490) |
| 11:52:10 | restart | 隔离/崩溃后剩余 1 节点 < quorum 2，提前重启 node0 |
| 11:52:10 | kill_leader | kill node0 → 新 leader node0 用时 554 ms，node0 追平 0.0 ms |
| 11:52:10 | query | query k0 → query key=k0 found=1 value=v0（2 ms） |
| 11:52:11 | halt | SIGTERM 全部节点，退出码 {'0': 0, '1': 0} |
| 11:52:11 | halt | 所有节点 SIGTERM 退出 |

## 3. 证据怎么读（每行对应一个真实功能）

| 观测 | 说明 | 对应的实现 |
|---|---|---|
| 启动就绪 | 2 个进程从空盘恢复、完成选举的时间 | `RecoverFromWal` + `StartElection`（两阶段 PreVote） |
| ACK N/N | 客户端拿到成功的条数；每一条都经过 fsync-before-ACK 与多数派提交 | `Propose` → `WalWriter` → `Apply` → `AdvanceCommitLocked` |
| snapshot_index / GC 次数 / 段数 | 自动快照把状态机序列化落盘，随后回收 WAL 整段 | `TakeSnapshot` → `SnapshotStore::Save` → `CompactWal` → `TruncateBefore` |
| kill -9 leader 后的新 leader | 崩溃后重新选主；重启节点追平日志 | `RaftLoop` + `StartElection` + `ReplicateOnce` |
| 线性一致读 k0 = v0 | leader 上的线性一致读（ReadIndex 简化版） | `Query` + `StateMachine::Query` |
| 一致性检查 | 并发写/读 k0 的历史 + 一个不可能成立的负例，交给 C++ `CheckLinearizable` 判定 | `linearizability.h`（单寄存器回溯检查器） |
| 隔离 follower / 隔离 leader | 双向丢包后：少数派是否影响写、leader 被隔离后是否重选、恢复后是否收敛 | `TcpTransport::SetNetworkFaults` + `ShouldDrop` + `RaftLoop`/`CheckQuorum` |
| SIGTERM 退出码 | 停机时先停 Raft/连接，再排空组提交，退出码 0 | `Shutdown` → `StopRaft` → `Stop` → `WalWriter::Stop` |

> 边界：这是单机演示环境（2 进程）；ReadIndex 为简化版、没有成员变更/mTLS；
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
