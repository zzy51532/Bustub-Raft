# P0（T09 + T14）正确性收口 —— 回滚点与证据（2026-11-27）

> 依据：`docs/整合/22_Phase5实施计划.md` §9 P0、`docs/整合/17_Phase4后续执行计划.md` T09/T14 任务卡。
> 本批次**只修正确性**，不做 Phase 5 装配重构；**未改** wire / disk / CMake / 61 API（`ReplicaServer`
> 公有段签名逐字未动，`tcp_transport.h` 仅注释）。`build/` 未触碰；构建在 `build-linux`（WSL Ubuntu）完成。

## 1. 回滚点

| 目录 | 内容 |
|---|---|
| `before/` | 修改前的 6 个核心文件（`raft_node.h/.cpp`、`snapshot_service.h/.cpp`、`tcp_transport.h/.cpp`），来源 `%TEMP%\p5_t09_backup` |
| `after/` | 修改后的 6 个核心文件 + 2 个测试文件（`test/replica/raft_p0_regression_test.cpp`、`test/recovery/multi_node_test.cpp`） |
| `SHA256SUMS_before` / `SHA256SUMS_after` | 上述文件的 SHA256 |

回滚方式（文件快照，与 doc20 §7.3 相同）：

```bash
cp artifacts/rollback/p5_t09_20261127/before/raft_node.h        src/include/replication/raft_node.h
cp artifacts/rollback/p5_t09_20261127/before/raft_node.cpp      src/replication/raft_node.cpp
cp artifacts/rollback/p5_t09_20261127/before/snapshot_service.h src/include/replication/snapshot_service.h
cp artifacts/rollback/p5_t09_20261127/before/snapshot_service.cpp src/replication/snapshot_service.cpp
cp artifacts/rollback/p5_t09_20261127/before/tcp_transport.h    src/include/replication/tcp_transport.h
cp artifacts/rollback/p5_t09_20261127/before/tcp_transport.cpp  src/replication/tcp_transport.cpp
```

说明：两个测试文件是**追加式**改动（新增 T-03/04/05/15 与 T-09/10 用例；并因 R-INV-14 准入校验把
`raft_p0` 里两组非法 lease 配置改成安全配置）。只回滚 6 个核心文件时，新用例会以"红"的方式暴露
修复点被撤销（这正是 doc17 要求的"记录先红证据"），而原有用例在安全 lease 配置下仍可通过；
若要完全回到 P0 前树，还需删除两个测试文件里 `P0/T09 定向测试` 与 `T14 定向测试` 两段注释块包住的新增内容。

## 2. 修复清单（逐条对应风险项）

| 风险项 | 修复位置 | 要点 |
|---|---|---|
| R-SNAP-10 / R-LK-07 / R-SNAP-09 | `snapshot_service.h/.cpp`、`raft_node.h/.cpp`、`tcp_transport.cpp` ctor | `SnapshotContext::apply_guard`（取 `RaftNode::apply_mutex_`，经新增 `RaftNode::ApplyMutex()` 借用），`TakeSnapshot` 的"读 last_applied+term → 序列化/落盘"整体在 guard 内；锁序 `take_latch_ → apply_mutex_ → latch_ → StateMachineHost::latch_`，无反向路径。标号与内容同一时刻，term 也不再分两次读 |
| R-INV-06 | `raft_node.cpp` `StartElection` no-op 失败分支、`Propose` 失败分支 | WAL `Append/fsync` 失败时在 `log_append_latch_` 内 `log_.TruncateFrom(index)` 回滚内存日志；`Propose` 失败回复 `success=false`、`index=0`，不返回成功 |
| R-INV-09 | `raft_node.cpp` `MajorityIndexLocked`、`StartElection` no-op 成功路径 | self 进度改用 `min(log_.LastIndex(), persisted_index_)`；leader no-op 落盘成功后推进 `persisted_index_`（此前 no-op 从不推进，单节点无法提交上任 no-op） |
| R-INV-11 | `raft_node.cpp` `ReplicateOnce`、`Query` | 回复先按 `reply.term != round_term` 丢弃旧回包；`round_acks`/ReadIndex ack 只在 `reply.term == term && reply.success` 时计入；旧/失败回包不再推进 match/commit/lease |
| R-INV-12 | `raft_node.cpp` `Query` ReadIndex 注释 | 写清"空 AE 心跳是任期探针，不要求 follower 含读点；读点取确认后的 `commit_index_`" |
| R-INV-13 | `raft_node.cpp` `Query` | `peers[peer] <= 0` sentinel 改为唯一判据 `peer == node_id_` |
| R-INV-14 | `raft_node.h/.cpp`；`tcp_transport.h` 注释 | `LeaseConfigSafeLocked()`：`lease_duration + max_clock_drift + heartbeat < election_timeout`（`max_clock_drift_ms_` 由死配置变为安全边界）；`SetLeaseReadEnabled(true)` 不安全时**拒绝开启**并打 `lease_reject`；`LeaseValid()` / lease 续约 / Query 快路径都带运行时安全校验；`SetHeartbeatMs/SetElectionTimeoutMs/SetLeaseDurationMs/SetMaxClockDriftMs` 使边界失效时同步关闭 lease 并告警。61 API 的 `void` 签名保持 |
| R-INV-15 | `raft_node.cpp` | 新增 `QuorumSize/HasQuorum` 纯函数 + `QuorumAckedInCurrentTermLocked`（持 `latch_`）；PreVote、正式投票、CheckQuorum、lease 续约、ReadIndex 五处共用，不再各写 `size/2+1` |

## 3. 新增定向测试

| 用例 | 位置 | 断言 |
|---|---|---|
| T-03 `ConcurrentProposeKeepsWalOrderAcrossRestart` | `test/replica/raft_p0_regression_test.cpp` | 4 线程 × 200 并发 Propose 全成功后 Shutdown；重读 WAL 与状态机 apply 顺序逐条一致；新 server `RecoverFromWal` 后 `LogSize == applied` |
| T-04 `ConcurrentProposeAppliesExactlyOnce` | 同上 | 非幂等计数器状态机 + 4×50 并发：`counter == CommitIndex == LastApplied` |
| T-05 `ConcurrentSnapshotMatchesNonIdempotentState` | 同上 | 后台持续 Propose + 10 次并发 `TakeSnapshot`：每代快照恢复出的计数器 == 快照标号（标号落后于内容即失败） |
| T-15 `SingleNodeCommitRequiresFsync` | 同上 | 单节点 + `FaultyWalStorage` 第 2 次 AppendBatch 失败：`Propose.success=false`、`CommitIndex/LastApplied` 不前进、内存 `LogSize` 回滚、`PersistErrors=1` |
| T-09 `LeaseRejectsUnsafeConfig` | `test/recovery/multi_node_test.cpp` | 非法配置（400+20+5 ≥ 300）启用被拒、`LeaseValid()` 恒 false；改为安全配置（425 < 2000）后能正常生效 |
| T-10 `ReadIndexRequiresCurrentTermAck` | 同上 | 伪造 peer 回包 `term-1`（success=true）或同 term `success=false`：5 节点只有 2 个真实 ack 时 `Query.success=false`；真实回包恢复后读成功 |

## 4. 验收证据

- 必需 target（`build-linux`，RelWithDebInfo，WSL Ubuntu）：`election_test` 4、`prevote_test` 2、
  `multi_node_test` 8（`--gtest_repeat=10` 全绿）、`partition_test` 3、`log_replication_test` 9、
  `chunked_snapshot_test` 9、`linearizability_test` 7、`raft_p0_regression_test` 10 —— 全部 PASS，
  日志见 `artifacts/ci/p5_t09_20261127/logs/`。
- 广域回归 37 个复制层/恢复层 target（含 `snapshot_state`/`durability`/`compaction`/`crash_matrix`/
  `append_batch`/`fault_injection`/`dst`/`cluster_faults`/`raft_node`/`raft_state`/`s4_lifecycle` 等）
  全绿：`artifacts/ci/p5_t09_20261127/logs/broad_regression.txt`。
- `multi_node_test --gtest_repeat=10`：10/10 轮 PASS（`logs/multi_node_test_x10.log`）。

## 5. 残余事项（不在本批次范围，如实登记）

1. 本机 WSL 未安装 `clang-format`，`scripts/linux/format_check.sh` 会跳过；新增代码按仓库 Google 风格书写，
   但未跑格式化门禁。TSan 未在本批运行（仅要求 8 个 target；`build-tsan` 未触碰）。
2. `ReadIndex` 的 ack 条件按任务要求取"`term` 相等且 `success`"（更严格）：若多数 follower 长时间日志落后，
   严格读会失败而不是读到旧值——安全方向正确；日志追赶期间读延迟会上升，Phase 5 如需权衡可在后续任务评估。
3. node 级 lease 安全边界的 RTT 上界取 `heartbeat_ms_`（比 `replicationd` 现有 `rtt_margin=20ms` 更保守）；
   当 config 的 `heartbeat_ms > 20ms` 且 `election_timeout` 恰好卡边界时，`replicationd` 的旧校验可能放行、
   但 node 会在 `SetElectionTimeoutMs/SetHeartbeatMs` 时关闭 lease 并打 `lease_reject` 告警——属更安全侧行为，
   配置层统一校验留给 Phase 5 S2（本批不改 `config.*`/`startup.*`）。
4. R-SNAP-07 的"13 回调逐条契约表"未在本批补全（T04/C6 范围），现有类注释只覆盖锁上下文总则。
5. follower 侧 `AppendEntries` 的 WAL 落盘失败分支（`raft_node.cpp` 内 `persist_fail op=append_entries`）仍保留
   "返回 success=false、内存日志不回滚"的旧语义：它不在 doc17 T09 C2 的指定范围（C2 只列 no-op 与 Propose），
   且回滚需要与 `RewindTo` 协同；本批不改，登记给后续任务（Phase 5 S5b 搬迁前评估）。

## 6. 静态"不改项"验证

- **61 API**：`verify_api_61.py` 以 `before/tcp_transport.h` 为基线，按公有段去注释逐字比较：
  `ReplicaServer public decls: 65 -> 65 | compat(61): 61 61`、`PUBLIC_METHODS_EQUAL: True`、
  `PUBLIC_BODY_EQUAL: True`（日志 `artifacts/ci/p5_t09_20261127/logs/api61_check.txt`）。
- **wire**：`tcp_transport.cpp` 仅构造函数新增 `apply_guard` 接线（单 hunk）；`kMagic=0x314C5242`、
  `kProtocolVersion=3`、39 个 `Encode*/Decode*` 与 `FillAppendEntries` 未动。
- **disk**：WAL / SnapshotStore / SnapshotFile / HardState / SqlCommand / SQP5 文件均未改（无 diff）。
- **CMake**：根/子目录 `CMakeLists.txt` 与 `scripts/linux/ci.sh` 未改；未新增文件（测试追加在既有 target 文件内）。
- **文件改动范围**：备份时间点（2026-11-27 22:24）之后仅 6 个核心文件 + 2 个测试文件发生变更
  （`find -newer` 验证）；`build/` 未被触碰。

