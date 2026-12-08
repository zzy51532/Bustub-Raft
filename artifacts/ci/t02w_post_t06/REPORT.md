# T06 后 Windows 重建验证报告（RelWithDebInfo / Ninja / 全部 target + 39 recovery+replica 目标）

> 任务：`t02w-post-t06`（仅构建/测试；**未改源码/CMake**；**未删除 `build/`**）
> 执行：子代理 `t02w-post-t06`，2026-11-27 12:44–12:52（Asia/Shanghai）
> 平台：Windows 10.0.26200 · MinGW g++ 13.2.0 · CMake 3.31.6-msvc6 · Ninja 1.12.1 · 16 vCPU
> 构建目录：`build/`（**复用，未删除、未重新 configure**；RelWithDebInfo + Ninja）
> 源码快照：`T04 + T05 + T06 + T17 + T17F + t02w`（539 文件清单 SHA256 `3ce6a15f…`）
> 证据根：`artifacts/ci/t02w_post_t06/`

---

## 0. 结论（先看 5 条）

1. **构建 0 error / 0 warning**：`all` 默认目标 23/23 步、39 个 recovery/replica test 目标 63/63 步、
   其余 43 个 test 目标（`build-tests`，补齐“全部 target”）44/44 步，三者 exit 0；
   82/82 个测试 exe、13/13 个 `bin/*.exe` 工具均为 T06 源码重新链接。
2. **测试 39/39 目标全部可执行、全部 rc=0**：2 轮全量重复，每轮 **181 executed / 177 passed / 0 failed / 4 skipped**；
   XML 交叉校验（39 个 XML/轮）：tests=181、failures=0、testcase skipped=4；0 超时、0 `FAILED`、无残留进程。
3. **T06 未引入回归**：与 pre-T06（`artifacts/ci/t02w_rebuild`）对照，总量 **181/177/0/4 完全一致**；
   **39/39 目标逐目标计数完全一致**（`per_target_pre_vs_post.txt` 全部 `SAME`）。
4. **T06 确实参与了构建**：pre-T06 → 现树的源码差异恰为 T06 的 7 个文件（新增 `client_messages.h` + 6 个修改）；
   本轮 `all` 重新编译 9 个编译单元、39 个测试 exe 的 SHA256 **全部 39/39 变化**（说明测试跑在 T06 链接后的二进制上，
   而非复用 pre-T06 产物）。T06 未改任何 `test/` 文件，故用例数/结果不变符合预期。
5. **POSIX-only 差异全部为既有登记项、无新增平台差异**：34 个用例被 `#if !defined(_WIN32)` 编译掉
   （静态清单 `posix_only_inventory.tsv`，逐用例列出）；4 个运行时 `GTEST_SKIP`；1 个 Windows-only stub。
   恒等式：Linux 参考 214 = (181 executed − 1 stub) + 34 POSIX-only。

---

## 1. 源码快照与 T06 差异（构建/测试实际使用的树）

- 文件清单：`find src test tools -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.c' -o -name 'CMakeLists.txt' \)`，
  **539 个文件**，逐文件 SHA256 → `src_hash_prebuild.txt`，清单 SHA256
  `3ce6a15f097c46c7ae33b244eab3e1854947ac2601a5a86600c3b98feb158726`。
- **构建前 / 构建后 / 测试后三次复算清单完全一致**（`src_hash_postbuild.txt`、`src_hash_posttests.txt`）：
  构建与测试期间**无源码漂移**。
- 相对 pre-T06 快照（`artifacts/ci/t02w_rebuild/src_hash_prebuild.txt`，538 文件），差异**恰为 T06 的 7 个文件**
  （`src_delta_vs_pre_t06.txt`）：

| 文件 | 类型 | mtime | 现 SHA256（前 16 位） |
|---|---|---|---|
| `src/include/replication/client_messages.h` | 新增（消息头） | 11-27 11:03:12 | `3ff37b719dbf2d85…` |
| `src/include/replication/client_transport.h` | 修改 | 11-27 11:01:17 | `5eb33db2939bf6e8…` |
| `src/include/replication/in_memory_raft_transport.h` | 修改 | 11-27 11:00:06 | `fd26a8da5d480a68…` |
| `src/include/replication/tcp_transport.h` | 修改 | 11-27 10:59:59 | `1c5fc1c3312e0a6e…` |
| `src/include/bustub_replica/sql_replica_service.h` | 修改 | 11-27 11:00:06 | `6124a1a028967c59…` |
| `src/replication/snapshot_service.cpp` | 修改 | 11-27 11:00:06 | `299208606336922b…` |

- 根 `CMakeLists.txt` 未动：SHA256 `1e2e98878909077b08657945cac89c29b3e76ac64de8a662a1038fce923f3b99`。
- 本次任务**未写任何 `src/` / `test/` / `CMakeLists.txt`**；`build/build.ninja`（11-27 09:50 生成）与
  `build/CMakeCache.txt`（11-26 16:29）mtime/hash 未变 → 未重配、`build/` 未删除（4.5 GB 原样保留）。

---

## 2. 构建

### 2.1 命令

```bash
# (1) 全部默认目标（libbustub + 3 个工具 + 全部 bin 工具）
".../CMake/bin/cmake.exe" --build build -j 8
# (2) 39 个 recovery/replica test 目标（EXCLUDE_FROM_ALL，单独构建）
".../CMake/bin/cmake.exe" --build build -j 8 --target $(cat artifacts/ci/t02w_post_t06/targets39.txt)
# (3) 其余 43 个 test 目标，补齐“全部 target”
".../CMake/bin/cmake.exe" --build build -j 8 --target build-tests
```

### 2.2 结果

| 构建 | 步数 | exit | error | warning | 产物 |
|---|---|---|---|---|---|
| `all` | **23/23** | **0** | **0** | **0** | `lib/libbustub.a` 12:46:05；13/13 `bin/*.exe` 12:46:06–08 |
| 39 个 test 目标 | **63/63** | **0** | **0** | **0** | 39/39 `test/*.exe` 重新链接 12:46:27–12:46:56 |
| `build-tests`（其余 43 test + ctest 注册） | **44/44** | **0** | **0** | **0** | 43 个其余 test exe 重新链接；82/82 测试 exe 均为新产物；ctest 注册 **398** tests |

- 编译单元（`all`，9 个）：`raftctl.cpp`、`sql_replica_service.cpp`、`snapshot_service.cpp`、`replication-demo.cpp`、
  `bustub-sql-client/main.cpp`、`replicated_wal.cpp`、`replicationd.cpp`、`bustub-replica/main.cpp`、`tcp_transport.cpp`
  —— 正是受 T06 修改头文件（`tcp_transport.h` / `client_transport.h` / `client_messages.h` / `sql_replica_service.h` /
  `in_memory_raft_transport.h`）与 `snapshot_service.cpp` 影响到的单元。
- 测试目标编译 24 个单元、链接 39 个 exe（受 T06 头文件影响的 test 也重新编译）。
- 全部三份构建日志 error/warning 计数均为 **0**：`logs/build_all.log`、`logs/build_tests39.log`、`logs/build_alltests.log`。
- **构建错误：无**。

---

## 3. 测试方法（每进程独立 `%TEMP%` 前缀，2 轮）

- 每个测试进程启动前，把 `TEMP`/`TMP` 指向
  `C:/Users/Administrator/AppData/Local/Temp/t02w_post_t06/<run>/<target>/` 的**独立目录**（`TMPDIR` 置空），
  39 个进程互不共享临时目录；每轮开跑前整棵前缀删除重建。
  - 每轮 39 个 target 目录（`run1`/`run2` 各 39 个），其中 13 个目录实际产生临时文件，
    如 `chunked_snapshot_test/bustub_chunked_snapshot_test`、`wal_file_test/bustub_wal_test`、
    `sql_state_machine_test/bustub_sql_*`、`snapshot_state_test/bustub_snapshot_state_test_p<pid>`。
- 参数：`--gtest_brief=1 --gtest_output=xml:<...>/<target>.xml`；`timeout 240s`；`stdin=/dev/null`；cwd=仓库根。
- 轮次：run1 12:47:22–12:48:07（45 s），run2 12:48:12–12:48:54（42 s）。
- 计数来源：gtest stdout 汇总行 + XML `<testsuites tests/failures>` 与 testcase `<skipped>` 双路校验
  （每轮 39/39 个 XML 生成）。
- 脚本：`artifacts/ci/t02w_post_t06/run_tests39.sh`。

---

## 4. 测试结果

### 4.1 两轮总量（完全一致，且与 pre-T06 一致）

| 轮次 | 目标 | executed | passed | failed | skipped | rc≠0 | XML (tests/failures/skipped) |
|---|---|---|---|---|---|---|---|
| run1 | 39 | **181** | **177** | **0** | **4** | 0 | 181/0/4 |
| run2 | 39 | **181** | **177** | **0** | **4** | 0 | 181/0/4 |
| **pre-T06 对照** | 39 | **181** | **177** | **0** | **4** | 0 | 181/0/4 |

- 39/39 目标 rc=0；0 条 `FAILED`；0 次 timeout（最长单目标 `compaction_test` 11 s）；
  两轮 `summary.tsv` 的 `target/rc/ran/passed/failed/skipped` 逐行完全相同；
  两轮 39 个 exe SHA256 完全相同（测试期间二进制未被改动）。
- 逐目标结果：`tests/run{1,2}/summary.tsv`、`tests/run{1,2}/*.log`、`tests/run{1,2}/*.xml`。

### 4.2 与 pre-T06 对照（任务要求）

| 指标 | pre-T06（`artifacts/ci/t02w_rebuild`） | T06 后（本轮） | 变化 |
|---|---|---|---|
| executed | 181 | **181** | 0 |
| passed | 177 | **177** | 0 |
| failed | 0 | **0** | 0 |
| skipped | 4 | **4** | 0 |
| 逐目标计数 | — | — | **39/39 完全相同**（`per_target_pre_vs_post.txt`） |
| 39 个 test exe SHA256 | — | — | 39/39 变化（T06 重新链接，非复用旧产物） |

> T06 未修改任何 `test/` 源文件（`test/` 最新 mtime 仍为 11-27 10:20），因此用例集合不变；
> 本轮测试二进制全部由 T06 源码重新构建，0 失败说明 T06（消息头/传输层重构）无回归。

### 4.3 逐目标表

见 `table_per_target.md`（含 Linux 参考用例数、POSIX-only 编译掉数、pre-T06 与 post-T06 两轮计数）。
合计：Linux 参考 **214** 用例、Win executed **181**、pass **177**、fail **0**、skip **4**、POSIX-only **34**、Windows-only stub **1**。

---

## 5. POSIX-only 清单（任务要求登记）

### 5.1 编译期整用例排除（`#if !defined(_WIN32)`，共 **34** 个，静态扫描 `posix_only_inventory.tsv`）

| 目标 | 用例数 | 用例名（守卫行） |
|---|---|---|
| `append_batch_test` | 2 | `AppendBatchTest.FollowerCatchesUp5000EntryBacklog`(164)、`AppendBatchTest.LargePayloadsStayUnderFrameBudget`(169) |
| `auth_test` | 1 | `AuthTest.TokenHandshakeAcceptsCorrectAndRejectsMissingOrWrong`(44) |
| `chunked_snapshot_test` | 1 | `ChunkedSnapshotClusterTest.LeaderSendsSnapshotToLaggingFollower`(429) |
| `cluster_faults_test` | 1 | `ClusterFaultsTest.RealClusterHistoryIsLinearizableUnderFaults`(63) |
| `crash_matrix_test` | 4 | `CrashMatrixTest.CrashBeforeFsyncLosesOnlyTheInFlightRecord`(106)、`CrashMatrixTest.CrashAfterFsyncKeepsTheRecord`(119)、`CrashMatrixTest.CrashAtSegmentBoundaryStillRecovers`(130)、`CrashMatrixTest.NormalExitWritesAllTen`(150)——需 fork+waitpid |
| `durability_test` | 2 | `DurabilityTest.AckSurvivesKillNine`(261)、`DurabilityTest.VoteSurvivesKillNine`(303)——fork+kill -9 |
| `fault_rpc_test` | 1 | `FaultRpcTest.SetPeerFaultsDropsOutgoingRpcAndCanBeHealed`(56) |
| `metrics_test` | 2 | `MetricsTest.HttpEndpointsAndCounters`(136)、`MetricsTest.RpcScopeCountsFailuresPerType`(237)——POSIX raw socket |
| `multi_node_test` | 6 | `MultiNodeTest.FiveNodesElectAndReplicate`(191)、`MultiNodeTest.FiveNodesTolerateTwoFollowerFailures`(205)、`MultiNodeTest.FiveNodesLoseQuorumWithoutThree`(229)、`MultiNodeTest.ReadIndexRejectsStaleLeaderAfterPartition`(258)、`MultiNodeTest.LeaderNoopCommitsBeforeRead`(295)、`MultiNodeTest.LeaseReadFastPathAndPartitionFallback`(327) |
| `partition_test` | 2 | `PartitionTest.CrashedFollowerCatchesUpFromWal`(70)、`PartitionTest.RepeatedCrashesKeepCommittedPrefix`(127)——kill -9 + 重启 |
| `prevote_test` | 2 | `PreVoteTest.FailedPreVoteDoesNotBumpTerm`(222)、`PreVoteTest.PreVoteRoundPrecedesRealVote`(250)——raw socket |
| `replication_protocol_test` | 10 | `ReplicationProtocolTest.StatusFrameRoundTrip`(254)、`ReplicationProtocolTest.BadMagicClosesConnectionButServerSurvives`(274)、`ReplicationProtocolTest.OversizeFrameRejectedWithoutAllocating`(302)、`ReplicationProtocolTest.HugeEntryCountRejected`(326)、`ReplicationProtocolTest.FollowerReportsXLenWhenLogIsTooShort`(344)、`ReplicationProtocolTest.FollowerReportsXTermOnTermConflict`(363)、`ReplicationProtocolTest.FollowerAppendsOnMatchAndAdvancesCommit`(388)、`ReplicationProtocolTest.StaleTermRequestIsRejected`(412)、`ReplicationProtocolTest.StopIsIdempotent`(437)、`ReplicationProtocolTest.BackpressureRejectsBeyondConnectionCap`(446) |
| **合计** | **34** | |

### 5.2 运行时 `GTEST_SKIP`（Windows 上 4 个 skip，均有原因输出；`tests/run1/skips_detail.txt`）

| 用例 | 位置 | 跳过原因（原样） |
|---|---|---|
| `ReplicationConcurrencyTest.StatusQueryNotBlockedBySlowFollower` | `replication_concurrency_test.cpp:73` | `POSIX-only test` |
| `ReplicationProtocolTest.PosixOnly`（Windows-only stub） | `replication_protocol_test.cpp:490` | `raw socket 测试只在 POSIX 上跑` |
| `SymmetricRaftTest.ThreeNodesElectReplicateAndFailover` | `symmetric_raft_test.cpp:75` | `对称 Raft 目前只在 Linux 上验证（Windows 走 ReplicatedWal 那条路径）` |
| `WalCrashTest.KillNineLeavesRecoverablePrefix` | `wal_file_test.cpp:176` | `fork/kill 只在 POSIX 上可用` |

### 5.3 平台差异恒等式（无未登记差异）

**Linux 参考 214 = (Windows executed 181 − Windows-only stub 1) + POSIX-only 编译掉 34 = 180 + 34。**
34 个排除项均可定位到源码守卫（`posix_only_inventory.tsv` 逐行给出 target/case/guard_line），无静默缺失。
Linux 参考用例数 214 来源：`artifacts/ci/t02w_rebuild/linux_ref.tsv`（T02 Linux 基线 210 + T04 增量 +4）；
本轮未在 WSL 复跑（Linux 侧由 `t06-linux-ci` 并行执行），测试文件自 pre-T06 起未变，参考有效。

---

## 6. 与 pre-T06 的完整对照 / 变更说明

1. **源码**：仅 +7 个 T06 文件（见 §1），`test/`、根 `CMakeLists.txt` 不变。
2. **构建**：`build/` 复用未删未重配；增量重建 all + 39 test + 其余 43 test，0 error / 0 warning。
3. **测试**：2 轮 × 39 目标 = 78 进程，181/177/0/4 与 pre-T06 完全一致；逐目标 39/39 一致。
4. **二进制**：39/39 测试 exe SHA256 变化（T06 重新链接），且两轮测试期间 SHA256 稳定。
5. **无源码漂移**：构建前/后/测试后清单 SHA256 均为 `3ce6a15f…`。

---

## 7. 证据索引

| 文件/目录 | 内容 |
|---|---|
| `logs/env.txt` | 工具链版本、CMakeCache 关键项、build/ 时间戳 |
| `logs/build_all.log` / `logs/build_tests39.log` / `logs/build_alltests.log` | 三次构建完整输出（步数/错误/警告/exit） |
| `targets39.txt` | 39 个 recovery/replica 目标清单（构建与运行共用） |
| `src_hash_prebuild.txt` / `src_hash_postbuild.txt` / `src_hash_posttests.txt` | 539 文件 SHA256 清单（三次一致） |
| `src_delta_vs_pre_t06.txt` / `src_paths.txt` | 相对 pre-T06 的 7 文件差异 / 文件清单 |
| `run_tests39.sh` | 复跑脚本（每进程独立 TEMP 前缀、gtest brief + XML、240s 超时） |
| `tests/run{1,2}/summary.tsv` | 逐目标 rc/耗时/ran/pass/fail/skip + XML 计数 |
| `tests/run{1,2}/{*.log,*.xml}` | 39×2 份 stdout 与 gtest XML |
| `tests/run{1,2}/skips_detail.txt` / `failures_detail.txt` | 4 个 skip 用例+原因 / 空（0 失败） |
| `tests/run{1,2}/exe_sha256.txt` | 两轮 39 个 exe SHA256（两轮一致） |
| `posix_only_inventory.tsv` / `scan_posix_only.py` | 34 个 POSIX-only 用例 + 1 个 Windows-only stub 静态清单及扫描脚本 |
| `per_target_pre_vs_post.txt` | pre-T06 vs post-T06 逐目标计数（39/39 SAME） |
| `table_per_target.md` | 逐目标对比表 |
| `summary.json` | 机器可读汇总 |

---

## 8. 适用性声明

- 本报告结果对应**当前工作区源码快照**（含 T06，539 文件，清单 SHA256 `3ce6a15f…`），
  构建与两轮测试期间该快照无漂移；`build/` 为复用目录（未删除、未重配）。
- 全程未写 `src/` / `test/` / `CMakeLists.txt`；新增文件仅在 `artifacts/ci/t02w_post_t06/` 与
  `%TEMP%/t02w_post_t06/` 下（后者为测试临时目录，按轮次重建）。
