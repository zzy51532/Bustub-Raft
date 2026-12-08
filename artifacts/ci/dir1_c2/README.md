# 方向一 C2：写路径持久性（W1/W2）实施证据

> 任务：按 [`docs/整合/33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md) C2 与
> [`32`](../../../docs/整合/32_系统SLO与一致性契约.md)/[`34`](../../../docs/整合/34_崩溃矩阵与恢复语义.md)
> 执行 W1/W2 写路径硬化。
> 结论：**通过**（新增 12 用例 + 既有 C2 相关 target 全绿；ASan/UBSan/TSan 0；
> `verify_phase6.sh --static-only` PASS）。

## 1. 目标 → 实现/测试映射

| # | 任务要求 | 实现 | 测试证据 |
|---|---|---|---|
| 1 | `WalWriter::Append` 提供"写+fsync 完成"结果（不改调用兼容） | 既有签名/阻塞语义保持不变：返回 `true` ⇔ 该条已物理写入并 fsync；补充头文件契约注释。**未改 `WalStorage`/`WalLog`/`WalFile` 任何实现或磁盘格式** | `WalWriterAppendReturnsOnlyAfterFsync`（独立句柄立刻 recover）；`ProposeAckImpliesPersistCommitAndApply`（ACK 后 WAL 已有该条） |
| 1 | `Propose` 返回 success 前确保 持久化+多数派+commit+apply | `ApplyCommitted` 改为 `auto -> bool`；Propose 的 committed 分支先 apply，失败置 `success=false`（W4）；W2/W3 原有顺序保留并加注释 | `ProposeRequiresLeaderRole`（W1）、`ProposeWalFailureNeverAcksAndRollsBackMemoryLog`（W2）、`ProposeWithoutMajorityNeverAcks`（W3）、`ProposeApplyFailureNeverAcksThenRecovers`（W4） |
| 2 | follower `AppendEntries` 只有 WAL 成功才 ACK；失败回滚内存 log（TruncateFrom）并 `success=false`，match/next 不推进 | WAL 失败路径新增内存日志回滚：普通追加回滚到请求前；冲突截断场景恢复被替换的旧尾部；`reply.match_index=0`；`RewindTo` 成功时把 `persisted_index_` 夹回磁盘前缀 | `FollowerAckRequiresWalSuccessAndRollsBack`、`FollowerConflictRewindFailureRollsBackMemoryLog`、`FollowerWalFailureDoesNotAdvanceLeaderMatch`（leader 真 RaftNode 视角：match 停在 1） |
| 3 | P-2/P-3/F-2/F-3 接入 crash_point 探针（RaftNode 测试钩子/回调，不改 wire/disk） | `RaftDeps::RaftTestHooks`（5 个函数指针，默认全 `nullptr`）+ `WalWriter::SetIoTestHook`（P-2，默认 `nullptr`）。src/** 不 include `crash_point.h`；测试侧回调 → `crash_point::Hit` | `CrashPointChildWorkload` + `CrashPointsP2P3F2F3RecoverAsDocumented`（真崩 harness：fork+exec+`_exit(9)`，父进程同目录恢复断言；附 P-1/F-1） |
| 4 | 新增 `test/recovery/wal_ack_durability_test.cpp` 覆盖 ACK 四条件 / WAL 失败 / follower 回滚 / 重启恢复 | 新文件 12 用例（见 §3） | 本文件全部日志在 `logs/` |
| 5 | 不改 wire/disk/61 API/CMake 核心；不碰 `build/` | `raft_messages.h`/`client_messages.h`/`wal_*`/`snapshot_*`/`hard_state`/`tcp_transport*`/CMake 全未改（见 §5）；`build/` 未触碰；Linux 构建只在 `build-linux/` | `cmp` 对备份逐字节验证（§5） |

## 2. 源码改动（4 改 + 1 增）

| 文件 | 改动 |
|---|---|
| `src/include/replication/raft_node.h` | ① `RaftDeps` + `RaftTestHooks test_hooks{}`（默认 nullptr）；② `ApplyCommitted()` → `auto -> bool`；③ `apply_errors_` 计数 + `ApplyErrors()` accessor（不注册 metrics）；④ `AppendEntries`/`Propose` 的 ACK 契约注释（引 32 §3.1 W1–W4） |
| `src/replication/raft_node.cpp` | ① `ApplyCommitted` 返回 bool：`ApplyBatch` 抛异常 → `apply_errors_++` + `apply_fail` 事件 + 不推进 `last_applied_`；② 3 处调用点分别处理（Propose 不 ACK；AE/ReplicateOnce 只观测）；③ Propose 在 apply 成功后才置 `reply.success=true`；④ follower AE WAL 失败回滚内存日志（含冲突截断旧尾部恢复、`persisted_index_` 夹回、`match_index=0`）；⑤ P-1/P-3/F-1/F-2/F-3 钩子调用点（锁外/短临界区，默认 nullptr） |
| `src/include/replication/wal_writer.h` | ① `Append` 契约注释（true ⇔ write+fsync 完成）；② `IoTestHook` + `SetIoTestHook`（P-2，默认 nullptr）；③ `Task::processed` 用于 Loop 异常兜底 |
| `src/replication/wal_writer.cpp` | ① P-2 探针：IO 线程批次出队后、物理写之前调用 hook；② `Loop` 异常收口：异常不穿出 IO 线程，未处理任务标失败并唤醒等待者（`wal_io_exception` 事件） |
| `test/recovery/wal_ack_durability_test.cpp` | **新增**：独立 RaftNode rig（真实 WalFile/WalWriter/InMemoryRaftTransport）+ 测试替身（可注入 apply 异常状态机、可开关 WAL 失败装饰器）+ 崩溃点 hook + CrashHarness 真崩恢复用例 |

### ACK 契约（docs/整合/32 §3.1）落地后的关键顺序

```text
Propose:
  [W1] latch_ 内检查 role == LEADER
  log_.Append(entry)                        ← 内存日志
  [P-1 hook]  [W2] wal_writer->Append(entry) ← write+fsync（阻塞）
  [P-3 hook]
  persisted_index_ = max(...)               ← 只有 fsync 成功才推进
  [W3] 等 commit_index_ >= index（多数派 match >= index，且只提交当前 term）
  [W4] ApplyCommitted() == true  →  reply.success = true
       ApplyCommitted() == false →  reply.success = false（apply_fail 计数）
```

follower `AppendEntries`：

```text
latch_ 内改内存日志（冲突则 TruncateFrom + 记录被替换旧尾部）
锁外 WAL：RewindTo（冲突时）→ AppendBatch
  [F-1/F-2/F-3 hooks]
WAL 成功 → persisted_index_ 推进 → reply.success=true/match_index=LastIndex → ApplyCommitted（失败只计数）
WAL 失败 → 回滚内存日志（恢复旧尾部 / TruncateFrom 到请求前）→ persisted_index_ 夹回磁盘前缀
        → reply.success=false, match_index=0（leader 不推进 match/next，会重发）
```

## 3. 用例清单（新文件，12 个）

| 用例 | 覆盖 |
|---|---|
| `WalWriterAppendReturnsOnlyAfterFsync` | W2 基础：Append 返回即已 fsync（独立句柄 recover） |
| `ProposeRequiresLeaderRole` | ACK W1 |
| `ProposeAckImpliesPersistCommitAndApply` | ACK 正路径 W1+W2+W3+W4 |
| `ProposeWalFailureNeverAcksAndRollsBackMemoryLog` | ACK W2 失败：index=0、内存回滚、match/next 夹回、WAL 无残留、重试成功 |
| `ProposeWithoutMajorityNeverAcks` | ACK W3：本地已持久但无多数派 ⇒ 不 ACK（3 节点假 peer） |
| `ProposeApplyFailureNeverAcksThenRecovers` | ACK W4 / G1：apply 抛异常 ⇒ 不 ACK、`ApplyErrors()>0`、`last_applied_` 不推进、恢复后重试成功 |
| `FollowerAckRequiresWalSuccessAndRollsBack` | follower W2：WAL 失败 ⇒ success=false/match=0/内存回滚；重发幂等成功 |
| `FollowerConflictRewindFailureRollsBackMemoryLog` | follower F-2：冲突截断后 WAL 失败 ⇒ 内存日志完整回滚；重发后磁盘同步为新 term |
| `FollowerWalFailureDoesNotAdvanceLeaderMatch` | leader 视角：follower WAL 失败 ⇒ `PeerMatchIndex(1)` 不推进、commit 不推进；恢复后 ACK/提交 |
| `RestartRecoversAckedWalTailAndReapplies` | 重启恢复：WAL 尾部在、commit/applied 从 base 重来、重新当选后按序重放 apply |
| `CrashPointChildWorkload` | 子进程工作负载（仅 CrashHarness 调度；常规运行 SKIP，Windows 同理） |
| `CrashPointsP2P3F2F3RecoverAsDocumented` | 真崩 P-1/P-2/P-3/F-1/F-2/F-3 → 父进程恢复断言（记录数/内容/dedup） |

## 4. 运行证据

命令（WSL / build-linux）：

```bash
bash artifacts/ci/dir1_c2/run_c2_tests.sh          # 可复跑；--build 先构建
```

结果（日志见 `logs/`）：

| target | 结果 | 用例数 |
|---|---|---|
| `wal_ack_durability_test` | PASS（11 passed / 1 skip child-only） | 12 |
| `election_test` | PASS | 4 |
| `multi_node_test` | PASS | 8 |
| `log_replication_test` | PASS | 9 |
| `crash_matrix_smoke_test` | PASS（7 + 1 skip child-only） | 8 |
| `durability_test` | PASS | 6 |
| `fault_injection_test` | PASS | 5 |
| `raft_p0_regression_test` | PASS | 10 |
| `wal_log_test` | PASS | 15 |
| `wal_file_test` | PASS | 9 |
| `append_batch_test` | PASS | 2 |
| `crash_matrix_test` | PASS | 4 |
| `cluster_faults_test` | PASS | 1 |
| `partition_test` | PASS | 3 |
| `prevote_test` | PASS | 2 |
| `symmetric_raft_test` | PASS | 1 |
| `startup_test` | PASS | 11 |
| `sql_replica_service_test` | PASS | 2 |
| `replica_embedded_test` | PASS | 3 |
| `raft_node_test` | PASS | 23 |
| `transport_port_test` | PASS | 4 |

新增用例稳定性：`wal_ack_durability_test` 连续重复运行 3 次均 PASS（11 passed / 1 skip）。
CTest（`ctest --test-dir build-linux -R WalAckDurabilityTest`）：12 个用例注册，11 Passed + 1 Skipped
（`CrashPointChildWorkload` 只在 CrashHarness 子进程中运行，独立运行按设计 SKIP），0 failed。

崩溃探针手动复现（`logs/crash_probe_manual_evidence.log`，exit = `_exit(9)`）：

| 点 | 子进程 rc | WAL 文件字节 | 恢复记录数 | 期望（docs/34） |
|---|---|---|---|---|
| P-1 | 9 | 28（1 条 no-op） | 1 | 该条不存在 |
| P-2 | 9 | 28（1 条 no-op） | 1 | fsync 前丢失当前条 |
| P-3 | 9 | 64（no-op + 该条） | 2 | fsync 已成功的条目保留 |
| F-1 | 9 | 0 | 0 | 等价未收到 |
| F-2 | 9 | 37（截断到 1 条） | 1 | 截断前缀保留 |
| F-3 | 9 | 111（3 条） | 3 | fsync 后条目保留、重发幂等 |

Sanitizer（`logs/{asan,ubsan,tsan}_{build,run}.log`）：

- ASan（`detect_leaks=1`）：PASS，0 `AddressSanitizer/LeakSanitizer` 报告；
- UBSan（`-fno-sanitize-recover=all`）：PASS，0 `runtime error:`；
- TSan（`halt_on_error=0`）：PASS，0 `WARNING: ThreadSanitizer`。

静态门禁：

- `bash scripts/linux/verify_phase6.sh --static-only` → **PASS**（C1 disk-25 / A2/A3 61 API / S2 / S4 / S5 全 PASS；日志 `logs/p6_static.log`）。

### 4.1 关于 disk-25 基线的 2 个文件重基线（必须登记）

`verify_phase6.sh` 的 C1 是**整文件 sha256**，而 C2 的写范围为 `wal_writer.h/.cpp`。
本次对这两个文件的改动是：P-2 测试 IO 钩子（默认 `nullptr`）、Loop 异常兜底、`Append`
契约注释——**不改变任何 WAL/snapshot 落盘字节格式**（`WalRecord`/段头/快照 MANIFEST/
hard state 均未改；`WalStorage`/`WalLog`/`WalFile`/`wal_record.*` 哈希未变）。

按 [`p7_p4c/disk_format_rebaseline.md`](../../ci/p7_p4c/disk_format_rebaseline.md) 的既有
rebaseline 流程（Phase 7 P2a 同样只改这两个文件并重基线），本次：

- 旧/新 sha256 与**逐行 diff**：`frozen_header_diffs.md`；
- 基线文件改动前副本：`disk_format.sha256.before_c2`；
- 只更新 `artifacts/ci/p5_s1_baseline/disk_format.sha256` 中这 2 行，其余 23 行未变。

## 5. 未触碰面（与 %TEMP%\dir1_c2_backup 逐字节对比）

`UNCHANGED`：`wal_storage.h`、`wal_log.h/.cpp`、`tcp_transport.h/.cpp`、
`fault_injection.h/.cpp`、根 `CMakeLists.txt`、`test/CMakeLists.txt`。
另有备份但未改动的 `test/recovery/*` 与 `test/support/*` 文件（见备份 `SHA256SUMS`）。

- 61 API：`verify_phase6.sh` A2/A3 PASS（65 公有声明逐字一致）；
- wire：`raft_messages.h` / `client_messages.h` 无改动；
- disk：`wal_record.h`、`wal_file.*`、`wal_log.*`、`snapshot_*`、`hard_state.*`、
  `sql_command.*`、`wal_entry.h`、`log*`、`state_machine_host.*` 均未改（除上述 2 个
  wal_writer 文件的重基线说明）；
- `build/`：未触碰；Linux 构建与运行全部在 `build-linux/`（另在 `build-asan`/
  `build-ubsan`/`build-tsan` 复跑 sanitizer，未改其源码/配置语义）。

## 6. 回滚

备份：`%TEMP%\dir1_c2_backup\`（`files/` 为改动前源码镜像，`SHA256SUMS` 校验）。

```bash
# ① 恢复 4 个源文件（本次只有这 4 个既有文件被改动）
cp -a "$TEMP/dir1_c2_backup/files/src/include/replication/raft_node.h" \
      "$TEMP/dir1_c2_backup/files/src/include/replication/wal_writer.h" \
      src/include/replication/
cp -a "$TEMP/dir1_c2_backup/files/src/replication/raft_node.cpp" \
      "$TEMP/dir1_c2_backup/files/src/replication/wal_writer.cpp" \
      src/replication/
# ② 删除新增用例
rm test/recovery/wal_ack_durability_test.cpp
# ③ 还原 disk-25 基线（C2 之前版本）
cp artifacts/ci/dir1_c2/disk_format.sha256.before_c2 artifacts/ci/p5_s1_baseline/disk_format.sha256
# ④ reconfigure（测试 GLOB 必须重跑）并重建
cmake -S . -B build-linux && cmake --build build-linux -j"$(nproc)"
# ⑤ 复核：删除 artifacts/ci/dir1_c2 可选（证据目录只增不删）
```

等价补丁：`dir1_c2.patch`（unified diff，`patch -p1` 可正向应用/`-R` 反向回滚）。

## 7. 已知边界 / 残余风险

1. **apply 异常属不可恢复故障**：`ApplyCommitted` 捕获异常后不推进 `last_applied_`，
   批次中途已 apply 的前缀在后续重试中可能**重复应用**（状态机异常场景；调用方不 ACK，
   由上层重建/人工介入）。这是 G1 在最小切口下的语义边界，已在头文件注释。
2. **WAL 失败窗口内的并发追加**：若 follower 在 WAL IO 窗口内又被后台线程追加了 no-op
   （选举胜利），本实现不强行整体回滚（避免误删并发条目），改为 `append_entries_rollback_skipped`
   告警 + 返回失败。该窗口在 Raft 语义下安全（条目未 ACK/未持久），但内存可能与磁盘短暂
   不一致，重启后以 WAL 为准。
3. **W3 失败路径耗时**：多数派不可达时 `Propose` 仍按契约等待 10 s 硬 deadline 后才失败
   （测试用更高 term AE 提前退位以避免 10 s 等待）。这是既有 E1 语义，未改。
4. **Windows**：真崩需要 POSIX fork/exec，`crash_matrix_smoke_test` 与新增 crash 用例在
   Windows 按 doc33 §5.3 `GTEST_SKIP`；其余用例平台无关。
5. 钩子默认全 `nullptr`，生产入口（Builder/replicationd）不设置；C1 静态门禁的
   "src/** 不含 crash_point.h / 无非空默认钩子" 条件满足。
