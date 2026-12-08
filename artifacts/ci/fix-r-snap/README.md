# T04 R-SNAP-02/03/04 + B4 残留：改动与证据

> 任务：T04（doc17 §T04，C1–C5 中父任务指定的 4 项）
> 执行：2026-11-27 09:48–10:10（Asia/Shanghai），子代理 `t04-snapshot-contract`
> 写范围：`src/include/replication/snapshot_service.h`、`src/replication/snapshot_service.cpp`、
> `src/replication/tcp_transport.cpp`（SnapshotContext lambda 区 + install_base）、
> `src/include/replication/tcp_transport.h`（仅注释）、
> `test/recovery/chunked_snapshot_test.cpp`、`test/recovery/fault_injection_test.cpp`
> 未触碰：Windows `build/`、`build_support/`、`raft_node.*`（S4）、`snapshot_store.cpp`（T17）。

## 1. 备份与回滚点

改动前已备份 4 个源文件到 `%TEMP%\t04_backup\`
（`tcp_transport.h/.cpp`、`snapshot_service.h/.cpp`，09:48，与改动前工作区逐字节一致）。
回滚 = 把上述 4 文件拷回 `src/` 对应路径。仓库无 git，故未做 commit。

## 2. 四个修复点

| 项 | 位置 | 改动 |
|---|---|---|
| C1 R-SNAP-02 | `snapshot_service.cpp` `InstallChunk` | `adopt_leader`（hard-state fsync）只在 stage 起点 `offset==0` 或块 term 变化时调用；同 term 后续块只做一次不落盘的 `current_term()` 比较。新增成员 `snapshot_stage_adopted_term_` 缓存本 stage 已 adopt 的 term。 |
| C5 / B4-2 | 同上 | `reply.term` 在函数入口即赋值为 `current_term()`；adopt 失败、term 过期、restore/publish/install_base 失败等所有返回路径都带出本节点真实 term（旧实现 adopt 失败返回 0）。 |
| C2 R-SNAP-03/08 | `tcp_transport.cpp` `context.install_base` + `snapshot_service.cpp` | `SnapshotContext::install_base` 改为 `std::function<bool(int,int)>`；回调先 `wal_writer_->ResetAtBase` 成功后**才**推进 `log_.ResetToBase/commit/persisted/applied/wal_base`（失败时内存 base 不动 = 回滚语义），失败 `persist_errors_++` + `install_fail` 日志；`InstallChunk` 收到 false 后 `reply.success=false`、不推进 `SetPosition`、清 stage 让 leader 重试；restore/publish/install 失败统一计入 `persist_errors`（R-SNAP-08）。`LogStore::ResetToBase` 是纯内存 `void`（不会失败），所以可失败点只有 `WalWriter::ResetAtBase`，已全部检查。 |
| C3 R-SNAP-04 | `snapshot_service.cpp` `InstallChunk` 收尾段 | 顺序由「publish → restore → install_base」改为「**restore（先校验状态机能接受 payload）→ publish → install_base**」。restore 失败绝不 publish（商店里不会留下“装不上”的快照）；publish 失败时 base/WAL/内存都还没动；安装前对当前状态机做 best-effort 序列化，restore/publish 失败时回滚状态机，避免“状态机已换、日志没换”的半安装。 |
| C4 / B4-1 | `snapshot_service.h`、`tcp_transport.cpp`、`snapshot_service.cpp` `SendToPeer` | `on_higher_term` 由 `std::function<void(int)>` 改为 `std::function<bool(int)>`；lambda 在 `latch_` 内复查 term 后返回 `StepDownLocked` 的 fsync 结果；`SendToPeer` 拿到 false 时 `persist_errors++` + 记录 `persist_fail` 并让本轮发送失败（不再 `(void)` 吞掉）。 |

### 与 doc17 C3 字面顺序的偏差（有意）

doc17 C3 建议「restore → install_base → 最后 publish」。实现改为在 publish 与 install_base 之间把
install_base 放最后，原因：`install_base` 会 `ResetAtBase` 重写/清空 WAL（破坏性、不可回滚），
若 publish 失败发生在它之后，`store` 没有新快照而 WAL base 已前移，重启会落在
`RecoverFromWal` 的 "snapshot is older than the compacted wal" 死局。当前顺序下：

- restore 失败 → 没有任何 store/base 变更（R-SNAP-04 的原缺陷消除）；
- publish 失败 → base/WAL/内存均未动，状态机回滚，重启与重试都安全；
- install_base（WAL reset）失败 → store 已有本代快照，`RecoverFromWal` 以 store 的 base
  跳过 WAL 旧前缀（`wal_log.cpp:399-418`），重启仍成功（T-07 用例覆盖）。

## 3. 红 → 绿证据（WSL `build-linux`，Ubuntu / gcc / RelWithDebInfo + Ninja）

旧代码 = `%TEMP%\t04_backup` 备份；新测试 = 当前 `test/recovery/*`。

| 新增用例 | 旧代码（红） | 新代码（绿） |
|---|---|---|
| `ChunkedSnapshotTest.AdoptLeaderCalledOncePerInstallStage`（T-08 等价） | `adopt_calls == 3`（每块一次） | `adopt_calls == 1`（每 stage 一次） |
| `ChunkedSnapshotTest.AdoptFailureCarriesFollowerCurrentTerm`（C5/B4-2） | `reply.term == 0` | `reply.term == 5` |
| `ChunkedSnapshotTest.RestoreFailureDoesNotPublishSnapshotAndSurvivesRestart`（R-SNAP-04） | `store.LatestIndex()==5`、`PersistErrors()==0`、重启 `RecoverFromWal()` 失败 | `store.LatestIndex()==0`、`PersistErrors()>=1`、重启成功 |
| `FaultInjectionTest.InstallChunkWalResetFailureIsReportedAndSurvivesRestart`（R-SNAP-03） | `reply.success==true`、`PersistErrors()==0`、`SnapshotIndex()==2` | `reply.success==false`、`PersistErrors()>=1`、`SnapshotIndex()==0`、重启成功 |

红测日志见同目录 `red_*.log`，绿测日志见 `green_*.log`。

## 4. 全量结果（WSL `build-linux`，最终源码）

| target | 结果 |
|---|---|
| `chunked_snapshot_test` | 9/9 PASS（含 `ChunkedSnapshotClusterTest.LeaderSendsSnapshotToLaggingFollower`） |
| `snapshot_test` | 1/1 PASS |
| `snapshot_state_test` | 10/10 PASS |
| `log_replication_test` | 9/9 PASS |
| `fault_injection_test`（附加） | 5/5 PASS |

相邻复制层回归（附加）：`compaction_test 4/4`、`crash_matrix_test 4/4`、`durability_test 6/6`、
`replication_protocol_test 10/10`、`tcp_robustness_test 3/3`、`replication_concurrency_test 1/1`、
`election_test 4/4`、`partition_test 3/3`、`symmetric_raft_test 1/1`、`cluster_faults_test 1/1`、
`prevote_test 2/2`、`idempotency_test 4/4`，全部 exit=0。

## 5. 说明 / 未做项

- 未改 `snapshot_store.*`；与 T17（Windows B9 修 `SaveFromFile` 只读句柄）并行且写范围不相交。
  WSL 验收基于未含 T17 改动的 `snapshot_store.cpp`；Windows 侧合并树需由 Windows CI 复核。
- T-08 未直接统计 `HardState::Save` 次数（`HardState` 无写计数器，加计数器超出本任务写范围）；
  用「adopt 调用次数」作为等价证据：adopt 与 hard-state fsync 一一对应，同 stage 只调一次 ⇒
  1MB/64KB 快照的 hard-state fsync 从 ~16 次降到每 stage ≤1 次（term 变化再 +1）。
- doc17 C6（13 回调契约表）只补了文件头关键契约段，未做完整表格；C7（R-SNAP-05/06）为可选项未做。
