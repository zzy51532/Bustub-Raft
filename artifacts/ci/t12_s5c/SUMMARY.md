# T12 / S5c：follower 入站迁移 — 证据摘要

- 结果：**PASS**（无需回滚）
- R5c_before：当前 S5b 完成树；备份在 `%TEMP%\t12_backup\`（4 个文件，时间 2026-11-27 17:07）
- R5c_after：本目录对应的工作区（sha256 见 `after.sha256`）
- 组合 diff：`final.diff`（相对 `%TEMP%\t12_backup\`）

## 迁移内容（方法体 → RaftNode）

| 原 ReplicaServer 方法 | 去向 | Facade 侧 |
|---|---|---|
| `Vote` | `RaftNode::Vote`（public） | 一行转发 |
| `Apply` | `RaftNode::AppendEntries`（public，doc12 目标名） | `Apply` 一行转发 |
| `BecomeFollowerLocked` | `RaftNode::BecomeFollowerLocked`（private，ReplicaServer 为 friend） | 一行转发 |
| `StepDownLocked` | `RaftNode::StepDownLocked`（private） | 一行转发 |
| `PersistHardStateLocked` | S5b 已在 RaftNode（保留不变） | 一行转发（不变） |

- 新增借用依赖 `RaftDeps::stopping`：指向 `ReplicaServer::stopping_`（atomic，所有权/置位仍在 Facade，
  C15-6）；`RaftNode::AppendEntries` 入口快速失败语义与原 `Apply` 完全一致；`nullptr` = 未装配。
- 本树**没有**独立的 `AddEntries` helper：追加/截断 + 锁外 WAL 组提交批次逻辑原本就内联在 `Apply`，
  随 `Apply` 整体搬入 `RaftNode::AppendEntries`（token 级等价校验见下）。
- ReplicaServer 仍保留公开 `Vote`、私有 `Apply/BecomeFollowerLocked/StepDownLocked/PersistHardStateLocked`
  声明与一行转发，`ServeConnection` 分发改动为 0。

## 纯移动校验（token 级）

`verify_move.py`：去掉注释/空白后，对迁移前后函数体做 token 序列比较（先把 `raft_core_.`→`core_.`、
`wal_writer_`→`deps_.wal_writer`、`stopping_.load()`→`STOPPING()` 归一）：

```
Apply -> AppendEntries identical tokens: True len 2821 2821
Vote identical tokens: True len 1335 1335
BecomeFollower/StepDown identical tokens: True len 383 383
```

## 构建 / 测试（build-linux，WSL Ubuntu，RelWithDebInfo，g++ 15.2）

`run_tests.sh` → 最终树全量重编 16 步 + 运行（日志 `logs/`）：

| target | 结果 |
|---|---|
| election_test | 4/4 PASS |
| prevote_test | 2/2 PASS |
| multi_node_test | 6/6 PASS |
| partition_test | 3/3 PASS |
| log_replication_test | 9/9 PASS |
| fault_injection_test | 5/5 PASS |

合计 **29/29 PASS**；`election_test` 起该表全套**重复跑第二遍**仍全绿（`*.repeat.log`）。
追加证据：`raft_p0_regression_test`（直接调 `server.Vote` 的回归集）6/6 PASS（`logs/raft_p0_regression_test.log`）。
`build.log` / `build_extra.log` 无 warning/error；工作区最终 sha256 与 `after.sha256` 一致（构建发生在最终编辑之后）。

## 范围

- 修改文件仅 4 个：`src/include/replication/tcp_transport.h`、`src/replication/tcp_transport.cpp`、
  `src/include/replication/raft_node.h`、`src/replication/raft_node.cpp`。
- 未触碰：`RaftLoop/StartElection/ReplicateOnce/Propose/Query`、分块安装、wire 编解码、磁盘格式、CMake；
  `build/`、`snapshot_service.*`、`snapshot_store.*` 均无改动。
- 行数：`tcp_transport.cpp` 3321 → 3151（-170）；`raft_node.cpp` 568 → 794（+226）；
  `tcp_transport.cpp` 内 `raft_core_` 引用 323 → 270（剩余属 S5d/S5e 范围）。

## 回滚

失败时回滚：`cp %TEMP%\t12_backup\{tcp_transport.h,tcp_transport.cpp,raft_node.h,raft_node.cpp}` 回到
`src/include/replication/`、`src/replication/`。本次未使用（全部通过）。
