# T13 / S5d：leader 循环与客户端路径迁移 — 证据摘要

- 结果：**PASS**（无需回滚）
- R5d_before：当前 S5c 完成树；备份在 `%TEMP%\t13_backup\`（4 个文件，2026-11-27 17:27）。
  与 `artifacts/ci/t12_s5c/after.sha256` 逐字节一致（PROVENANCE_MATCH，见 `before.sha256`）。
- R5d_after：本工作区（sha256 见 `after.sha256`）；组合 diff `final.diff`（相对备份）。
- 迁移脚本 `apply_s5d.py`（断言式替换，恰好命中一次才写文件）、纯移动校验 `verify_move.py`、
  构建/运行脚本 `run_tests.sh` / `run_extra.sh` / `make_evidence.sh` 全部随证据保留。

## 迁移内容（方法体 → RaftNode，ReplicaServer 只留一行转发）

| 原 ReplicaServer 方法 | 去向 | RaftNode 可见性 | Facade 侧 |
|---|---|---|---|
| `RaftLoop` | `RaftNode::RaftLoop` | private | `void ReplicaServer::RaftLoop()` 一行转发 |
| `StartElection` | `RaftNode::StartElection` | private | 一行转发（friend） |
| `ReplicateOnce` | `RaftNode::ReplicateOnce` | private | 一行转发（friend） |
| `Propose` | `RaftNode::Propose` | public | 一行转发 |
| `Query` | `RaftNode::Query` | public | 一行转发 |
| `StartRaft` | `RaftNode::StartRaft` | public | 一行转发 |
| `StopRaft` | `RaftNode::StopRaft` | public | 一行转发 |
| `ResetElectionDeadlineLocked` | S5b 已在 RaftNode；本次迁移后其唯一调用点（RaftLoop/StartElection）已随方法体进入 RaftNode | private | 一行转发保留（S6 删声明） |

**Raft 线程所有权**：线程对象仍是 `RaftCore::raft_thread_`（RaftNode 拥有）。`RaftNode::StartRaft`
创建它、`RaftNode::StopRaft` 置 `core_.raft_stop_` 后 join；`tcp_transport.cpp` 中已无
`raft_thread_` 代码引用（仅剩一行说明注释）。

**新增 RaftDeps 借用钩子**（所有权/实现仍在 ReplicaServer，全部允许 nullptr；不是方法体迁移）：

| 钩子 | 用途 |
|---|---|
| `Histogram *snapshot_send_latency` | ReplicateOnce 锁外观测快照发送耗时（与迁移前同一对象，指标地址不变） |
| `void (*fill_append_entries)(const LogStore&, int, AppendEntriesRequest*)` | wire 侧组包函数留在 tcp_transport.cpp（预算常量/编码零迁移），RaftNode 锁内借用 |
| `std::mutex *lifecycle_latch` | B6/T05：与 Facade 的 Start/Stop/Shutdown 共用同一把生命周期锁 |
| `std::function<bool()> is_server_thread` | B6/T05：thread_local 线程归属判断（防 join 自己） |
| `std::function<void()> mark_server_thread` | RaftLoop 入口线程归属标记（等价于原 `tls_server_thread = this`） |
| `std::function<bool()> raft_start_allowed` | StartRaft 生命周期准入（kStopping/kTerminated/shutdown_done，调用时已持锁） |

## 纯移动校验（token 级，`verify_move.py`）

去掉注释/空白后，把迁移动作做定向归一化（`raft_core_.`→`core_.`、`wal_writer_`→`deps_.wal_writer`、
`stopping_.load()`→`STOPPING()`、线程归属/生命周期锁→钩子 token、ReplicateOnce 的 3 个钩子还原成
`FillAppendEntries`/`SendSnapshotToPeer`/`snapshot_send_latency_.Observe`），再逐 token 比较：

```
StartRaft      identical tokens: True  len 417 -> 417
StopRaft       identical tokens: True  len 263 -> 263
RaftLoop       identical tokens: True  len 1096 -> 1096
StartElection  identical tokens: True  len 4875 -> 4875
ReplicateOnce  identical tokens: True  len 2728 -> 2728
Propose        identical tokens: True  len 2679 -> 2679
Query          identical tokens: True  len 3265 -> 3265
VERIFY_MOVE_OK
```

红线逐条保留：`ReplicateOnce` "锁内组包 → 锁外逐 peer RPC → 锁外 SendToPeer → 每回包重取 latch"；
`Propose` 等待循环仍调用 `ReplicateOnce`；`Query` lease 四段判断 + `LastApplied` 轮询；
10ms / 1ms / 2s / 10s / 3× 常量零改动；StopRaft 先置标志再 join、未引入 condition_variable。

## 构建 / 测试（build-linux，WSL Ubuntu，RelWithDebInfo，g++ 15.2，ninja 1.13.2）

`run_tests.sh`：最终树 17 步构建（9 编译 + 8 链接）exit 0，`build.log` 中 warning/error 计数 0。

| target | 第 1 轮 | 第 2 轮（repeat） |
|---|---|---|
| election_test | 4/4 PASS | 4/4 PASS |
| prevote_test | 2/2 PASS | 2/2 PASS |
| multi_node_test | 6/6 PASS | 6/6 PASS |
| partition_test | 3/3 PASS | 3/3 PASS |
| log_replication_test | 9/9 PASS | 9/9 PASS |
| symmetric_raft_test | 1/1 PASS | 1/1 PASS |
| linearizability_test | 7/7 PASS | 7/7 PASS |
| **合计** | **32/32 PASS** | **32/32 PASS** |

追加（`run_extra.sh`）：

| 额外 target / 压测 | 结果 | 相关性 |
|---|---|---|
| `multi_node_test --gtest_repeat=10` | 10/10 轮全绿 | doc12 S5d 验收的时序敏感点 |
| `raft_p0_regression_test` | 6/6 PASS | 直接调用 `Propose`/`StartRaft`/`StopRaft` |
| `s4_lifecycle_regression_test` | 7/7 PASS | 并发 Stop/StartRaft、own-thread 拒绝、Stop 后拒绝 |
| `chunked_snapshot_test` | 9/9 PASS | 覆盖 `ReplicateOnce` 的快照发送分支（SendToPeer 钩子） |

轮次说明：7 个验收 target 共跑 3 轮（首轮直跑 + run_tests.sh 两轮，最后一轮在最终树/最终 hash 上）；
最终一次统一复跑的 exit code 与 PASSED 计数见 `results.txt`（全部 `exit=0`，`OVERALL_FAIL=0`），
日志见 `logs/`（`*.log` = 验收轮，`*.repeat.log` = 重复轮，`*.final.log` = 最终复跑轮）。

## 范围 / 未触碰

- 修改文件仅 4 个：`src/include/replication/tcp_transport.h`、`src/replication/tcp_transport.cpp`、
  `src/include/replication/raft_node.h`、`src/replication/raft_node.cpp`。
  证据：`find src test tools docs CMakeLists.txt test/CMakeLists.txt -newermt "2026-11-27 17:28"` 只命中这 4 个文件。
- **未触碰**：`build/`（该目录在任务开始后无任何文件变化）、`snapshot_service.*`（mtime 09:57/11:00 未变）、
  `snapshot_store.*`、wire 编解码（`Encode*/Decode*` 零改动，`FillAppendEntries` 留在原处）、
  WAL/磁盘格式、`CMakeLists.txt`。
- 行数：`tcp_transport.cpp` 3151 → 2580（-571）；`raft_node.cpp` 794 → 1423（+629）；
  `tcp_transport.h` 700 → 708（+8）；`raft_node.h` 476 → 537（+61）。
- `tcp_transport.cpp` 内 `raft_core_.` 引用 270 → 92（剩余属 S5e 范围）。
- 遗留（预期，属 S5e/S6）：Facade 侧私有转发 `RaftLoop/StartElection/ReplicateOnce/
  ResetElectionDeadlineLocked/MajorityIndexLocked/AdvanceCommitLocked` 现已无调用者，按 S5c 先例保留到 S6 删声明；
  `ReplicaServer::SendSnapshotToPeer/LoadSnapshotForSend` 一行包装保留未删（快照方法体未迁移）。

## 证据文件

- `before.sha256` / `after.sha256` / `before/`（R5d_before 四文件副本）/ `backup_listing.txt`
- `apply_s5d.py`（迁移脚本，含"恰好命中一次"断言）/ `verify_move.py` + `logs/verify_move.log`
- `final.diff`（4 文件组合 diff）/ `linecounts.txt`
- `run_tests.sh` + `logs/build.log` + `logs/*_test.log` / `logs/*.repeat.log`
- `run_extra.sh` + `logs/build_extra.log` + `logs/{multi_node_test.repeat10,raft_p0_regression_test,
  s4_lifecycle_regression_test,chunked_snapshot_test}.log`
- `env.txt`（工具链版本）

## 回滚

失败时回滚（本次未使用）：

```bash
cp %TEMP%\t13_backup\tcp_transport.h   src/include/replication/
cp %TEMP%\t13_backup\tcp_transport.cpp src/replication/
cp %TEMP%\t13_backup\raft_node.h       src/include/replication/
cp %TEMP%\t13_backup\raft_node.cpp     src/replication/
```

回滚点关系：`R5d_before` = `R5c_after`（hash 已核对）；`R5d_after` = 本目录 `after.sha256`。
