# T14 / S5e：删除 ReplicaServer 的 `RaftCore &raft_core_` 别名 — 证据摘要

- 结果：**PASS**（未触发回滚）
- R5e_before：当前 S5d 完成树；4 文件备份在 `%TEMP%\t14_backup\`
  （`C:\Users\Administrator\AppData\Local\Temp\t14_backup`，2026-11-27 17:53），
  与 `artifacts/ci/t13_s5d/after.sha256` 逐字节一致（见 `before.sha256` / `backup_listing.txt`）。
- R5e_after：本工作区（sha256 见 `after.sha256`）；组合 diff `final.diff`（相对备份）。
- 迁移脚本 `apply_s5e_node.py` / `apply_s5e_facade.py`（断言式替换，恰好命中才写文件）、
  等价性校验 `verify_s5e.py`、构建/运行脚本 `run_tests.sh` / `run_extra2.sh` /
  `make_evidence.sh` 全部随证据保留。

## 0. 一句话

删除 `ReplicaServer::raft_core_` 引用别名（`RaftCore &raft_core_{raft_node_.MutableCore()}`）与
`RaftNode::MutableCore()`；`tcp_transport.h/.cpp` 里剩余的 **92 行 / 108 个 `raft_core_` 访问
全部为 0**，改为经 RaftNode 新增的 **19 个访问器 / 命令**：11 个 SnapshotContext 回调与
SetMetrics 的 2 个内联临界区收敛为 RaftNode 方法（11 个回调试 token 级等价，见 §4；
2 个指标临界区逐行保留），其余装配 / SQL / 指标 / 认证路径改为 `Latch()` / `ApplyLatch()`
借用同一把锁 + 语义访问器。
**未移动任何已有方法体、未改语义 / 格式 / CMake；未触碰 `build/`、`snapshot_service.*`。**
build-linux 指定 8 个 target 构建 exit 0、0 warning/error，两轮共 **41/41 PASS**。

## 1. ReplicaServer 的 `raft_core_` 删除明细

| 对象 | 动作 |
|---|---|
| `RaftCore &raft_core_{raft_node_.MutableCore()};` 成员 | **删除**（ReplicaServer 不再持有引用别名） |
| `RaftNode::MutableCore()`（private） | **删除**（唯一使用者即上面的别名；`grep MutableCore` 全仓 0） |
| `ReplicaServer::InvalidateLeaseLocked()`（private inline） | **删除**：全仓无调用者，且函数体是 `raft_core_.lease_term_ = -1` 直写；等价能力在 RaftNode（`SetClusterPorts` 等路径已由 RaftNode 处理） |
| `friend class ReplicaServer` | **保留**：ReplicaServer 仍有 6 个一行转发方法（`RaftLoop` / `StartElection` / `ReplicateOnce` / `ResetElectionDeadlineLocked` / `MajorityIndexLocked` / `AdvanceCommitLocked`）调用 RaftNode 的 private 方法，按 S5c/S5d 先例保留到 S6；注释已改为"不再允许借 friend 直接读写 core_" |

ReplicaServer 保留字段全部为 Facade 必备：`id_ / port_ / bind_address_`、`raft_node_`、
依赖装配（`wal_storage_ / snapshot_file_ / hard_state_ / wal_writer_ / state_machine_host_ /
snapshot_service_ / snapshot_store_`）、生命周期（`lifecycle_latch_ / lifecycle_ / shutdown_latch_ /
shutdown_done_ / stopping_ / thread_ / stop_ / stopped_ / started_at_`）、网络连接
（`listen_socket_ / connections_latch_ / connections_ / workers_ / max_connections_ /
requests_ / rejected_ / auth_token_ / fault_injection_enabled_`）、SQL handler、
指标对象（7 个 Counter/Histogram + `snapshots_total_` 等 + `metrics_`）。无任何 Raft 状态字段。

## 2. 新增的 RaftNode 访问器 / 命令（19 个 + `RaftMetricRefs`）

`raft_node.h` 新增第 131 行 `struct RaftMetricRefs`；类内在 S5d 段之后新增
"`===== S5e：Facade 去别名后的访问器 / 命令`" 段（不移动方法体，只封装原临界区）。

| 类别 | 方法 | 原 Facade 内联代码 |
|---|---|---|
| 锁借用 | `Latch()` / `ApplyLatch()` | `raft_core_.latch_` / `.apply_latch_` 的 `std::scoped_lock` |
| 快照回调 | `SnapshotTermAt` / `SnapshotBaseIndex` / `CompactRaftLog` / `ClusterSize` / `OnHigherTerm` / `OnSnapshotSent` / `AdoptLeader` / `InstallBase` | 构造函数里 8 个 SnapshotContext lambda 的 body（含注释原样迁入） |
| 观测 | `PersistErrors` / `WalBaseIndex` / `LeaseReads` / `LeaseFallbacks` | `persist_errors_.load()` / `wal_base_index_.load()` / `lease_reads_total_.Value()` / `readindex_fallbacks_total_.Value()` |
| 指标 | `MetricRefs()` / `ClusterPorts()` / `FollowerLagEntries()` | SetMetrics 里的 `&raft_core_.xxx_`、锁内复制 `cluster_ports_`、follower-lag gauge lambda |
| transport | `Transport()` / `SetTransportLocked()`（调用方持 `Latch()`） | `raft_core_.transport_` 读 / SetTransport 锁内赋值 |

原 `last_applied` / `current_term` / `last_log_index` 三个回调直接复用已有 getter
（`LastApplied` / `Term` / `LogSize`），未新增锁点（见 §4 计数）。

## 3. tcp_transport.h / .cpp 的 92 行访问点去向

| 位置（before 行号） | 原写法 | 现在 |
|---|---|---|
| 1135-1222（11 个 SnapshotContext lambda） | `std::scoped_lock lock(raft_core_.latch_); ...` | `raft_node_.LastApplied()` / `SnapshotTermAt` / `SnapshotBaseIndex` / `CompactRaftLog` / `Term` / `ClusterSize` / `OnHigherTerm` / `OnSnapshotSent` / `AdoptLeader` / `LogSize` / `InstallBase` |
| 1232 `snapshot_metrics.persist_errors` | `&raft_core_.persist_errors_` | `raft_node_.MetricRefs().persist_errors` |
| 1426 / 1437（SetSnapshotStore / SetStateMachine） | `lock(raft_core_.latch_)` | `lock(raft_node_.Latch())`（deps 同步仍在同一临界区） |
| 1451-1454（HandleSql） | 锁内读 term/leader/role | `lock(raft_node_.Latch())` + `raft_node_.State()`，同一次临界区 |
| 1494（InstallSnapshotChunk） | `lock(raft_core_.apply_latch_)` | `lock(raft_node_.ApplyLatch())`（1 → 1，R-SNAP-01 锁序不变） |
| 1523-1594（SetMetrics） | `&raft_core_.appends_total_` 等 11 个 + wal_base_index / persist_errors gauge + transport RPC 指标 + 锁内复制 cluster_ports_ + follower-lag lambda | `raft_metrics = raft_node_.MetricRefs()`（同一地址的 11 个指针）+ `WalBaseIndex()` / `PersistErrors()` + `Transport()` + `ClusterPorts()` + `FollowerLagEntries()`（B6/LK15-01 的"锁内复制 → 锁外注册"不变） |
| 1613-1614（SetTransport） | `lock(raft_core_.latch_); raft_core_.transport_ = transport;` | `lock(raft_node_.Latch()); raft_node_.SetTransportLocked(transport);`（`snapshot_service_->SetTransport` 仍在同一临界区内） |
| 1622（SetAuthToken） | `lock(raft_core_.latch_)` | `lock(raft_node_.Latch())`（auth token 复制的同一把锁） |
| 1739-1748（SetPeerFaults） | `raft_core_.transport_` ×3 | `auto *transport = raft_node_.Transport();`（同一对象） |
| 1763-1765（Stats） | 锁内读 leaderId/role | `lock(raft_node_.Latch())` + `raft_node_.State()` |
| 1850（ServeConnection auth） | `lock(raft_core_.latch_)` | `lock(raft_node_.Latch())` |
| 头文件 291 / 351 / 352 / 569 | `raft_core_.persist_errors_` / `lease_reads_total_` / `readindex_fallbacks_total_` / `InvalidateLeaseLocked` | `raft_node_.PersistErrors()` / `LeaseReads()` / `LeaseFallbacks()`；`InvalidateLeaseLocked` 删除 |

注释同步：`tcp_transport.h` 顶部契约段新增"记号"说明（S5e 起 `core_.` 指 RaftNode 内部
RaftCore 成员），并把全文 59 处注释里的 `raft_core_` 记号统一为 `core_`；`tcp_transport.cpp`
的 25 处注释同样归一。最终 **`grep -c raft_core_`：tcp_transport.h = 0、tcp_transport.cpp = 0**
（`raft_node.h/.cpp` 仅剩 12 / 5 处历史注释说明，无代码引用）。

> 范围说明：本步按任务要求只做"删别名 + 访问器/命令化"，**不移动方法体**，因此
> `struct RaftCore` 仍作为 RaftNode::core_ 的聚合结构存在；doc12 步骤 5e 里更进一步的
> "RaftNode 内部 `core_.x → x`、删除 struct、`grep raft_core_` 全仓为空"属于后续（S6）。
> 全仓 `grep -rn raft_core_ src test tools` 现在只命中 raft_node.h/.cpp 的历史注释。

## 4. 纯等价性校验（`verify_s5e.py`，日志 `logs/verify_s5e.log`）

去掉注释/空白后，把 before 里 lambda body 归一化（`raft_core_.`→`core_.`、去锁行、
`wal_writer_`→`deps_.wal_writer`、回调固定 `return true` 去除、`core_.log_`→`Log()` 映射），
与新 RaftNode 方法 body 逐 token 比较：

```
last_applied     identical tokens: True  len 18  -> 18
term_at          identical tokens: True  len 36  -> 36
base_index       identical tokens: True  len 22  -> 22
peer_count       identical tokens: True  len 28  -> 28
on_higher_term   identical tokens: True  len 40  -> 40
on_snapshot_sent identical tokens: True  len 105 -> 105
adopt_leader     identical tokens: True  len 62  -> 62
install_base     identical tokens: True  len 165 -> 165
current_term     identical tokens: True  len 22  -> 22
compact_raft_log identical tokens: True  len 22  -> 22
last_log_index   identical tokens: True  len 22  -> 22
VERIFY_OK
```

临界区迁移计数：

- Facade 侧 `raft_core_.latch_` 获取点 **20 → 7**（−13 = 11 个快照回调 + SetMetrics 的
  cluster_ports 复制 / follower-lag gauge 2 个内联临界区；其中 3 个回调复用已有 getter，
  `raft_node.cpp` 只新增 **+10** 个 `core_.latch_` 获取点）；
- Facade 侧 `apply_latch_` 获取点 **1 → 1**（`InstallSnapshotChunk`，R-SNAP-01 锁序不变）；
- `verify_s5e.py` 同时断言：before/ 副本 == R5e_before、当前树 == after.sha256、
  两个 Facade 文件 `raft_core_` = 0、无 `RaftCore &` 成员、`MutableCore` 全仓 0。

## 5. 构建 / 测试（build-linux，WSL Ubuntu，RelWithDebInfo，g++ 15.2，ninja 1.13.2）

最终树编译（`rebuild_libbustub.sh`）：删掉本次改动的 2 个 TU 对象后强制重编 + 重链
libbustub，4 步（`replicated_wal.cpp`（间接依赖）/ `raft_node.cpp` / `tcp_transport.cpp` 编译 +
`libbustub.a` 链接）exit 0、0 warning/error（`logs/build_libbustub.log`，前后源码 sha256 不变）。
`run_tests.sh`：8 个验收 target 在最终 lib 上重新链接（`build.log` 8 步全为链接）exit 0、
0 warning/error，随后两轮运行。

| target（任务指定 8 个） | 第 1 轮 | 第 2 轮（repeat） |
|---|---|---|
| election_test | 4/4 PASS | 4/4 PASS |
| prevote_test | 2/2 PASS | 2/2 PASS |
| multi_node_test | 6/6 PASS | 6/6 PASS |
| partition_test | 3/3 PASS | 3/3 PASS |
| log_replication_test | 9/9 PASS | 9/9 PASS |
| symmetric_raft_test | 1/1 PASS | 1/1 PASS |
| linearizability_test | 7/7 PASS | 7/7 PASS |
| chunked_snapshot_test | 9/9 PASS | 9/9 PASS |
| **合计** | **41/41 PASS** | **41/41 PASS** |

追加（`run_tests.sh` extra）：

| target / 压测 | 结果 | 相关性 |
|---|---|---|
| `multi_node_test --gtest_repeat=10` | 10/10 轮全绿 | S5d 记录的时序敏感点 |
| `raft_p0_regression_test` | 6/6 PASS | 直接调用 `Propose` / `StartRaft` / `StopRaft` |
| `s4_lifecycle_regression_test` | 7/7 PASS | 并发 Stop/StartRaft / 生命周期 |

附加回归（`run_extra2.sh`，非任务指定，覆盖本步改动的全部调用面）：

| 覆盖点 | target | 结果 |
|---|---|---|
| SnapshotContext 回调（term_at/base_index/compact/install_base/on_higher_term/on_snapshot_sent/adopt） | snapshot_state_test / compaction_test / durability_test / snapshot_test / crash_matrix_test | 10/4/6/1/4 PASS |
| SetMetrics 指标注册 / gauge | metrics_test | 3/3 PASS |
| auth token 锁路径 | auth_test / tcp_robustness_test / fault_rpc_test | 1/3/1 PASS |
| transport 访问器 / 故障注入 | fault_injection_test / cluster_faults_test | 5/1 PASS |
| 持久化恢复 / 入站 / 协议 / 仿真 | append_batch_test / log_recovery_test / replication_protocol_test / dst_test | 2/1/10/8 PASS |
| **合计 15 个 target** | | **60/60 PASS**；`build_extra2.log` warning/error = 0 |

补充（`run_unit.sh`）：`raft_node_test` 23/23 PASS（RaftNode 公开 API 单测）、`raft_state_test`
9/9 PASS、`transport_port_test` 4/4 PASS；`scripts/linux/check_layers.sh` → `[layers] ok`。

轮次说明：8 个验收 target 在最终树上共跑 4 轮（两次 `run_tests.sh` × 每轮 round1/round2；
最近两轮在"强制重编 libbustub + 重新链接"后的最终二进制上），全部 41/41 PASS；
返回码与 PASSED 计数见 `results.txt`（全部 exit=0），日志见 `logs/`。

## 6. 范围 / 未触碰（`scope.txt`）

- 修改文件仅 4 个：`src/include/replication/tcp_transport.h`、`src/replication/tcp_transport.cpp`、
  `src/include/replication/raft_node.h`、`src/replication/raft_node.cpp`。
  证据：`find src test tools CMakeLists.txt test/CMakeLists.txt -newermt "2026-11-27 17:50"` 只命中这 4 个文件。
- **未触碰**：`build/`（该目录无任何文件变化）、`snapshot_service.*`（mtime 仍是 09:57 / 11:00）、
  `CMakeLists.txt` / `test/CMakeLists.txt`（mtime 未变）、wire 编解码、磁盘格式、测试源码。
- 行数：`tcp_transport.cpp` 2580 → 2506（−74）；`raft_node.cpp` 1423 → 1557（+134）；
  `tcp_transport.h` 708 → 708（±0：−1 成员 −1 死方法 + 契约注释净增）；
  `raft_node.h` 537 → 611（+74）。

## 7. 回滚（本次未使用）

```bash
cp %TEMP%\t14_backup\tcp_transport.h   src/include/replication/
cp %TEMP%\t14_backup\tcp_transport.cpp src/replication/
cp %TEMP%\t14_backup\raft_node.h       src/include/replication/
cp %TEMP%\t14_backup\raft_node.cpp     src/replication/
```

## 8. 证据文件

- `before.sha256` / `after.sha256` / `before/`（R5e_before 四文件副本）/ `backup_listing.txt`
- `apply_s5e_node.py` / `apply_s5e_facade.py`（断言式替换脚本）
- `verify_s5e.py` + `logs/verify_s5e.log`（token 级等价 + 引用清零 + 临界区计数）
- `final.diff`（4 文件组合 diff，933 行）/ `linecounts.txt` / `scope.txt`
- `rebuild_libbustub.sh` + `logs/build_libbustub.log`（最终树完整编译证据）
- `run_tests.sh` + `logs/build.log` + `logs/*_test.log` / `*.repeat.log`
- `run_extra2.sh` + `logs/build_extra2.log` + 15 个附加回归日志
- `run_unit.sh` + `logs/build_unit.log` / `logs/{raft_node_test,raft_state_test,transport_port_test}.log`
  + `logs/check_layers.log`（RaftNode 单测 36/36 PASS、分层检查 ok）
- `results.txt`（全部 exit code / PASSED 计数 / warning 计数）
- `env.txt`（工具链版本）
