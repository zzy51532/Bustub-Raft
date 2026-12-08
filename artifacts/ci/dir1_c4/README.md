# 方向一 C4 实施证据：恢复确定性（RecoverFromWal 统一顺序 + FENCE 失败策略）

> 任务来源：[`docs/整合/33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md) C4（W4 快照一致性）
> 与 [`docs/整合/34_崩溃矩阵与恢复语义.md`](../../../docs/整合/34_崩溃矩阵与恢复语义.md) §8（恢复语义总表）/ §12（r3 新增：恢复确定性）。
> 执行者：Agent `dir1-c4-recovery`；日期：2026-11-29（Asia/Shanghai）。
> **结论：通过**。`RaftNode::RecoverFromWal` 固定为九步恢复顺序并逐步 fail-fast；快照 CRC 错
> 回退上一代、全坏 FENCE；WAL 缺段/空洞 FENCE、尾部 torn tail 截断到前一条并记录；
> WAL/HST1 term 回退 FENCE；新增 `recovery_determinism_test`（7 例）覆盖正常恢复/回退/截断/
> 缺段/term 回退/重复恢复幂等/重启 checksum；5 个要求 target + 49 个回归 target 全绿（422 例）；
> `verify_phase6.sh --static-only` PASS（disk-25 重基线 4 文件、**61 API 未变**）；
> `check_layers.sh` / `lint_docs.py` PASS。
> **未触碰** `build/`、wire 字节格式、disk 字节格式、61 API、根/`test`/`tools` CMakeLists 核心。

## 1. 任务 → 实现 → 证据映射

| # | 任务要求 | 实现 | 证据 |
|---|---|---|---|
| 1 | **统一 RecoverFromWal 顺序**：打开 WAL/CURRENT → 选最新完整快照（CRC/MANIFEST，失败回退上一代）→ 状态机 restore → 从 snapshot+1 扫 WAL → torn tail 截断 → 校验 index 连续/term 不回退/无空洞 → 重放 → 设置 commit/applied → 加载 HST1 | `src/replication/raft_node.cpp` `RecoverFromWal` 重写为九步（注释逐步编号 0–8）；步骤 0 由装配方 `WalLog::Open` 完成（段头 CRC/段链校验）；步骤 1 调用新增 `SnapshotStore::SelectLatestValid`；步骤 4 在 RaftNode 侧做尾部 term 单调性 + 首条 term ≥ base_term；步骤 7 加载 HST1 并校验 term 不回退；失败统一 `FailRecovery`（`recovery_fence` 事件 + `RecoveryDiag()`） | `test/recovery/recovery_determinism_test.cpp` 7 例；`RecoveryDiagnostics`（`raft_node.h`）字段逐项断言 |
| 2 | **快照 CRC 错回退上一代，仍无则 FENCE** | `snapshot_store.h/.cpp` 新增 `SnapshotSelection` + `SelectLatestValid()`：从新到旧逐代 `ParseManifest`（MANIFEST 字段/目录名一致）+ `ValidateGeneration`（state.bin 尺寸 + **流式 CRC32**）；`Load()` 语义保持不变（生成/发送路径不降级） | `CorruptLatestSnapshotFallsBackThenFencesWhenAllCorrupt`：snap-6 翻字节 → 回退 snap-3 启动成功（`snapshot_recovery_fallback index=3 rejected=1`）；再坏 snap-3 → `snapshot_fence` 拒绝启动 |
| 3 | **WAL 缺段/空洞 FENCE** | `wal_log.h/.cpp`：`ValidateSegmentChain`（相邻段 `next.start == prev.start + prev.records`；Open 即校验）+ `ValidateSegmentLayout`（第一段必须覆盖 base+1）+ `Recover` 逐条隐式下标连续校验；段头 CRC 校验（此前未校验） | `MissingSegmentsFenceStartup`：中间段缺失 → `wal hole: segment ... starts at 5, expected 3`（Open 拒绝）；首段缺失 → `wal_fence: wal index hole: recovered index 3 but expected 1` |
| 4 | **记录 CRC 错截断到前一条并记录** | `WalLog::ScanSegmentFile`：只在最后一段尾部允许截断，截断量计入 `WalRecoveryDiagnostics{truncated_bytes, truncated_segments}` 并打 `wal_torn_tail` 事件（segment/records/dropped_bytes） | `TornTailIsTruncatedAndRecoveryContinues`：半记录 13B → `dropped_bytes=13`、文件物理截断、继续追加下标连续；最后一条记录 CRC 错 33B → 截断后 `LogSize=2` |
| 5 | **term 回退 FENCE** | ① RaftNode 校验 WAL 尾部 term 单调不减且首条 ≥ base_term；② 加载 HST1 后校验 `hard_state.term ≥ max(base_term, tail max term)`（term/vote 被回滚 = 一任期两票风险） | `TermRegressionFencesStartup`：WAL term 3,3,2 → `term_fence: wal term regression at index 3 (term=2 < previous=3)`；HST1 term=1 而日志 term=3 → `term_fence: hard state term 1 < log term 3 (hard state rolled back)` |
| 6 | 新增 `test/recovery/recovery_determinism_test.cpp`：正常恢复、快照损坏回退、WAL 半记录截断、缺段、term 回退、重复恢复幂等、restart 状态 checksum | 新增文件（7 个 `TEST`）；真实 `WalLog + SnapshotStore + HardState + WalWriter + RaftNode` 直接装配（与生产 Builder 同一套依赖），软故障构造（损坏文件/截断/改 term），不依赖 fork → Windows 可跑 | 7/7 PASS；`--gtest_repeat=3 --gtest_shuffle` 3 轮全绿（`logs/recovery_determinism_repeat3.log`） |
| 7 | 不改 61 API（新增内部/诊断接口可），保持现有测试兼容；构建 build-linux 的 recovery_determinism/durability/crash_matrix/snapshot_state/log_recovery；失败回退 | `tcp_transport.h` 0 改动（A3 逐字等于 61 API 基线）；新增仅内部接口（`RecoveryDiag()` / `SelectLatestValid` / `WalRecoveryDiagnostics`）；未改 CMake；先备份 87 文件到 `%TEMP%\dir1_c4_backup\`（含 `SHA256SUMS`，可整目录回滚） | 要求 5 target 全绿；49 target 回归全绿；`logs/static_gate_phase6.log`（C1/A2/A3/S2 PASS）；`logs/backup_delta.log`：87 文件中仅 7 个预期文件变化 |

## 2. 源码改动（8 个源码/头文件 + 新测试 + 文档/证据）

| 文件 | 改动 |
|---|---|
| `src/replication/raft_node.cpp` | `RecoverFromWal` 重写为九步确定性恢复；快照选择走 `SelectLatestValid`（回退诊断）；WAL/HST1 term 不回退校验；失败 `FailRecovery`（FENCE 事件 + 诊断）；`RecoveryDiag()/FinishRecovery` 实现 |
| `src/include/replication/raft_node.h` | 新增 `RecoveryDiagnostics` 结构（快照/ WAL 截断/ term/ commit/applied/HST1 字段）+ `RecoveryDiag()` 内部访问器 + `FailRecovery/FinishRecovery` 私有声明；`RecoverFromWal` 契约注释同步 |
| `src/replication/snapshot_store.cpp` | MANIFEST 解析抽成 `ParseManifest`（`ReadGeneration` 行为逐字保留）；新增 `ValidateGeneration`（流式 CRC32）与 `SelectLatestValid`（恢复专用：最新完整代，损坏回退上一代）；`Load` 语义不变 |
| `src/include/replication/snapshot_store.h` | 新增 `SnapshotSelection` + `SelectLatestValid()` 声明 + 私有 `ParseManifest/ValidateGeneration` 声明 |
| `src/replication/wal_log.cpp` | 段头 **CRC 校验**；`ValidateSegmentChain/ValidateSegmentLayout`（缺段/空洞 FENCE）；`Recover` 逐条下标连续校验；尾部截断诊断 + `wal_torn_tail` 事件；`Open` 诊断重置 |
| `src/include/replication/wal_log.h` | 新增 `WalRecoveryDiagnostics` + `LastRecoveryDiagnostics()` + `ValidateSegmentChain/ValidateSegmentLayout/FailRecovery` 声明 + 诊断字段 |
| `src/include/replication/crc32.h` | `Crc32` 拆成 `Crc32Init/Update/Final`（返回值逐位相同），供快照 `state.bin` 流式校验；不属于 disk-25 |
| `src/bustub_replica/replica_builder.cpp` | 仅恢复顺序注释（`RecoverFromWal` 内含 HST1；随后 `LoadHardState` 是幂等重读）；代码路径不变 |
| `test/recovery/recovery_determinism_test.cpp` | **新增**：7 例恢复确定性测试（见 §3） |
| `docs/整合/34_崩溃矩阵与恢复语义.md` | 修订记录 r3 + 新增 §12「恢复确定性」：九步顺序 / 失败策略 / 7 个验收用例（契约先行） |
| `artifacts/ci/p5_s1_baseline/disk_format.sha256` | disk-25 中 4 文件按 doc31 §6.2 重基线（新增说明块；旧值留档 `dir1_c4/disk_format.sha256.before_c4`） |
| `artifacts/ci/dir1_c4/**` | 本证据包（README / frozen_header_diffs / run 脚本 / logs） |

> `raft_messages.h` / `client_messages.h` / `tcp_transport.*` **0 改动**；根 / `test` / `tools`
> CMakeLists **0 改动**（新增测试由既有 `GLOB_RECURSE` 自动发现，reconfigure 即可）。

## 3. 测试结果（本机 Linux/WSL，RelWithDebInfo，`build-linux/`）

| target | 结果 |
|---|---|
| `recovery_determinism_test`（新增） | **7 PASS**：`NormalRecoveryReplaysSnapshotAndWalTail` / `CorruptLatestSnapshotFallsBackThenFencesWhenAllCorrupt` / `TornTailIsTruncatedAndRecoveryContinues` / `MissingSegmentsFenceStartup` / `TermRegressionFencesStartup` / `RepeatedRecoveryIsIdempotent` / `RestartStateChecksumIsStable` |
| `durability_test` | 6 PASS |
| `crash_matrix_test` | 4 PASS |
| `snapshot_state_test` | 10 PASS |
| `log_recovery_test` | 1 PASS |
| 回归矩阵（49 target，逐字保留既有 target） | **49/49 绿，394 例 PASS**（清单见 `run_c4_recovery_tests.sh` 的 `REGRESSION_TARGETS`；明细 `logs/regression_matrix.log` / `logs/reg_*.log`） |
| **合计** | **422 例 PASS / 0 FAIL**（要求 5 target 28 例 + 回归 394 例） |

关键恢复事件（`logs/recovery_determinism_test.log` 原文，证明"回退/截断/FENCE 均被记录"）：

```text
warn  event=snapshot_recovery_fallback index=3 term=1 rejected=1
error event=recovery_fence reason=snapshot_fence: no complete snapshot generation in .../snap (2 checked, last: rejected snapshot generation snap-3: state.bin crc mismatch)
warn  event=wal_torn_tail segment=.../wal-000000001.log records=3 dropped_bytes=13
warn  event=wal_torn_tail segment=.../wal-000000001.log records=2 dropped_bytes=33
error event=recovery_fence reason=wal_fence: wal index hole: recovered index 3 but expected 1 (base=0, ...)
error event=recovery_fence reason=term_fence: wal term regression at index 3 (term=2 < previous=3)
error event=recovery_fence reason=term_fence: hard state term 1 < log term 3 (hard state rolled back)
```

## 4. 边界与重基线

- **61 API**：`ReplicaServer` 公有声明 65 条 = 冻结基线（兼容 API 61 条），`A2/A3` PASS（`logs/static_gate_phase6.log`）。
- **disk 25**：`wal_log.h/.cpp`、`snapshot_store.h/.cpp` 只改校验/诊断/顺序，**字节布局未变**；
  按 doc31 §6.2 走"仅代码/头文件"重基线（旧→新哈希 + 逐行 diff 见
  [`frozen_header_diffs.md`](frozen_header_diffs.md)）；`sha256sum -c` → **25/25 OK**（`logs/disk_format_check.log`）。
- **wire**：`raft_messages.h` / `client_messages.h` / `tcp_transport.*` 未改；`S2` PASS。
- **构建面**：根/`test`/`tools` CMakeLists 未改；`build/` **0 文件被写**（mtime 保持 2026-11-28 16:15），
  全部构建只在 `build-linux/`。
- **回滚**：`%TEMP%\dir1_c4_backup\`（87 文件 + `SHA256SUMS`）可整目录恢复；本阶段新增文件
  `test/recovery/recovery_determinism_test.cpp` + `artifacts/ci/dir1_c4/**` 删除即可；
  disk-25 用 `dir1_c4/disk_format.sha256.before_c4` 还原；doc34 回退 r3/§12。

## 5. 残余风险（诚实登记）

1. **更严格 = 更早拒绝启动**：缺段/空洞、WAL/HST1 term 回退以前可能"静默错恢复"，现在 FENCE。
   这是 doc34 §8 的显式选择（拒绝启动优于错恢复），P0 可用性影响：需要人工修复磁盘/从副本
   重新同步后才能启动（`/readyz` 层面即不可用，符合 fence 语义）。
2. **快照流式 CRC 校验带来一次额外顺序读**：恢复时 `state.bin` 先流式校验、再交给状态机
   （SQL 机器 `RestoreFromFile` 也是流式）。大库（GB 级）启动 IO 约翻倍，但内存不翻倍；
   RTO 影响需在 C7 SLO soak 里实测（本阶段只做正确性）。
3. **HST1 term ≥ 日志 term 的前提**：生产写路径满足（抬 term 先落 HST1 再写日志）；手工拼装的
   WAL + 旧 HST1（测试/运维脚本）会被 FENCE——按契约这是**正确**行为，已写进 doc34 §12.2。
4. **`SnapshotStore::Load` 仍不降级**：恢复路径用新的 `SelectLatestValid`；快照发送/生成路径继续
   "最新代坏了就报错"，避免把旧代发给 follower（跨节点一致性）。两者差异已在头文件注释写明。
5. **平台**：新增用例全为软故障构造（损坏文件/截断/改 term），无 `fork`，Windows 也可跑；
   本次只在 Linux/WSL `build-linux` 验证（不含 ASan/TSan，属 CI full 阶段）。

## 6. 复跑命令

```bash
# 要求 5 target + 回归矩阵（日志落 artifacts/ci/dir1_c4/logs/）
bash artifacts/ci/dir1_c4/run_c4_recovery_tests.sh --regression

# 只跑要求 target
bash artifacts/ci/dir1_c4/run_c4_recovery_tests.sh

# 恢复确定性用例单独重复跑（防 flake / 验证确定性）
./build-linux/test/recovery_determinism_test --gtest_brief=1 --gtest_repeat=3 --gtest_shuffle

# 边界门禁
sha256sum -c artifacts/ci/p5_s1_baseline/disk_format.sha256   # 25/25 OK
bash scripts/linux/verify_phase6.sh --static-only             # C1/A2/A3/S2 PASS
bash scripts/linux/check_layers.sh                            # ok
python3 scripts/lint_docs.py                                  # ok：72 个文件
```
