# 方向一 C5：term / vote / lease 安全（执行证据）

> 依据：`docs/整合/33_方向一正确性硬化方案.md` C5（W5 崩溃矩阵 / 测试钩子）、
> `docs/整合/32_系统SLO与一致性契约.md` §5（读/lease）、§7（I1/I4/I5/I10/I14）、
> `docs/整合/34_崩溃矩阵与恢复语义.md` §6（A-1…A-4）。
>
> 执行时间（UTC）：见 `run_timestamp_utc.txt`；构建目录 `build-linux`（WSL Linux，RelWithDebInfo）。
> 改动前备份：`%TEMP%\dir1_c5_backup\`（`C:\Users\Administrator\AppData\Local\Temp\dir1_c5_backup`），
> 含 `raft_node.h/.cpp`、`raft_state.h`、`hard_state.*`、`config.*`、`startup.*`、`test/` 与
> `backup_20261129_025402.tar`。

## 1. 结论

| 项 | 结果 |
|---|---|
| 新增测试目标 `term_vote_lease_safety_test` | **14/14 PASS**（`--gtest_repeat=3` 亦全绿） |
| 必跑既有目标 `election/prevote/multi_node/partition/crash_matrix_smoke` | **全 PASS** |
| 回归（durability/crash_matrix/fault_injection/snapshot_atomicity/install_atomicity/symmetric_raft/dst/linearizability/replica_embedded/replica_app/s4_lifecycle） | **全 PASS**（`regression_summary.txt`） |
| 补充回归（replica_no_setter_after_start/replica_config/startup/sql_replica_service） | **全 PASS**（`regression2_summary.txt`） |
| `verify_phase6.sh --static-only` | **PASS**（C1 disk 25 / A2 / A3 全 PASS） |
| `check_layers.sh` | **ok** |
| 冻结面 | wire/disk-25/61 API/CMake 核心 **未改**（`untouched_files.txt`） |

## 2. 代码改动（仅 2 个既有文件 + 1 个新测试）

### 2.1 `src/include/replication/raft_node.h`

| 改动 | 说明 |
|---|---|
| `RaftDeps::monotonic_now` | 可注入单调钟（`std::function<steady_clock::time_point()>`，默认 `nullptr` = `steady_clock::now()`）。只用于 lease/选举 deadline/心跳节流等单调时间语义；墙钟不受影响。 |
| `RaftTestHooks` 新增 4 个 A 类探针 | `mid_apply_batch`(A-1)、`after_apply_before_last_applied`(A-2)、`after_apply_before_reply`(A-3)、`after_apply_before_ack`(A-4)，全部默认 `nullptr`。 |
| `RaftTestHooks::hard_state_save_fail` | I4/I5 软故障注入（返回 true = 本次 HST1 落盘失败），默认 `nullptr`；用于证明"落盘失败绝不产生外部效果"。 |
| `StepDownLocked(term, leader_id, voted_for=-1)` | 新增 `voted_for` 形参：投票路径把"抬 term + 记票"合并成一次 fsync。 |
| `BecomeCandidateLocked()` | 正式选举的"抬 term + 投自己"统一入口（与 StepDown 同一套先落盘语义）。 |
| `PersistTermVoteLocked(term, voted_for)` | 按**目标值**落盘 HST1（不改内存），是 term/vote 变更"先落盘"的原语。 |
| `MonotonicNow()` / `LeaseValidLocked()` | 统一时间源；lease 有效性唯一判定（含 `max_clock_drift` 到期余量）。 |

### 2.2 `src/replication/raft_node.cpp`

| 改动 | 对应的不变量/契约 |
|---|---|
| **term 变更统一走三个原语**：`StepDownLocked`（外部更高 term）、`BecomeCandidateLocked`（自选举）、`BecomeFollowerLocked`（同 term 降级）。term/vote 变更一律 **先 fsync HST1，成功后才改内存并产生外部效果**；失败时内存 term/vote 与磁盘一致（不制造撕裂），但立即作废 leader 契约（role→FOLLOWER、清 `current_term_committed_`、失效 lease、重置选举 deadline）。 | I4/I5、R-INV-04、I1 |
| `Vote()` 重排：先用**当前日志**判 up-to-date；高 term 一次落盘 `(term, candidate)` 后才 `granted=true`；同 term 重复投票幂等（不重复 fsync）；同 term 换候选人/过期 term 拒绝。 | I4/I5、§5.4.1 |
| lease 到期判定 `now + max_clock_drift < lease_expiry`（`LeaseValidLocked`），`Query` 的 lease 快路径与复检统一走它；`ReplicateOnce` 续约用同一注入时钟。 | R-INV-14、SLO-C2 |
| `ApplyCommitted`：仅当 A-1 探针非空时逐条 `Apply` 并逐条回调（测试模式）；生产仍一次 `ApplyBatch`。A-2 探针在 `last_applied_` 写回前。 | doc34 A-1/A-2 |
| `AppendEntries` / `Propose`：A-3（apply 完成、reply 未发）与 A-4（ACK finalize、即将返回）探针。 | doc34 A-3/A-4 |
| 选举/心跳/CheckQuorum/last_ack/Query lease 判定等时间读取改走 `MonotonicNow()`；10 s/2 s 等待与延迟指标仍用真实时钟。 | SLO、可测试性 |

### 2.3 新增 `test/replica/term_vote_lease_safety_test.cpp`（14 例）

装配方式：直接构造 `RaftNode`（内存 transport + 真实临时 HST1 + `FaultyClock` 注入 + `KvStateMachine`），
不占端口、不 sleep 等过期，边界确定性可重复。

| # | 用例 | 覆盖 |
|---|---|---|
| 1 | `ConfigValidationRejectsUnsafeLease` | startup 层拒绝不安全 lease（公式/边界相等/负漂移/长度 0/预算不足） |
| 2 | `RuntimeLeaseEnableRejectsUnsafeConfig` | 运行期 `SetLeaseReadEnabled` 拒绝不安全配置；改回安全不自动重开；显式开启后恢复 |
| 3 | `HigherTermVoteStepsDownLeaderAndPersistsBeforeReply` | 高 term 拉票 → 一步降级 + lease/committed 清理 + **磁盘 HST1 已有新 term/票**才 granted |
| 4 | `VotePersistFailureGrantsNothing` | 投票落盘失败：granted=false、内存 term 不超前磁盘、磁盘不变；恢复后同请求可投 |
| 5 | `LeaderVotePersistFailureStepsDownWithoutAdvancingTerm` | leader 落盘失败：立即作废 leader 契约但 term 不超前磁盘；恢复后重试成功 |
| 6 | `DuplicateVoteIsIdempotentButSameTermReVoteRejected` | 重复投票幂等、同任期改投拒绝、低 term 拒绝、更高 term 重新记票 |
| 7 | `CandidateTermBumpPersistFailureKeepsTermAndDisk` | 正式选举抬 term 也必须先落盘：HST1 失败不抬内存 term、不记自投票；恢复后正常当选并落盘 |
| 8 | `LeaseValidUsesInjectedClockAndDriftBoundary` | 有效窗口 = `lease - drift`：+9ms 有效 / +10ms 失效（20/10 配置） |
| 9 | `LeaseNeverValidWhenDriftConsumesWindow` | drift ≥ lease 时 lease 恒无效；严格 ReadIndex 仍可用 |
| 10 | `ClockJumpOnlyShortensLease` | 单调钟前跳 5s → lease 失效、读回退严格 ReadIndex（ReadIndex 回退计数 +1，lease 读计数不变） |
| 11 | `PartitionedOldLeaderStepsDownAndRejectsRequests` | 分区旧 leader：严格读失败；CheckQuorum 同 term 退位；写/读全拒、term 不变 |
| 12 | `ReadIndexIgnoresStaleTermAndFailedAcks` | 伪造旧 term / `success=false` ACK 不得计入 ReadIndex 多数派（R-INV-11） |
| 13 | `ApplyCrashPointProbesFireAtInstructionBoundaries` | A-1×3 → A-2 → A-3 → A-4 指令顺序、状态机/commit/applied 正确 |
| 14 | `ProposeAckProbesFireAfterApply` | Propose 成功路径 A-3/A-4 顺序与内容 |

## 3. 冻结面证据

- `unchanged_files.txt`（同目录 `untouched_files.txt`）：`raft_state.h`、`hard_state.*`、
  `config.*`、`startup.*` 与备份逐字节一致；`log_store.h`、`state_machine_host.*`、
  `raft_messages.h`、`client_messages.h` 与 C0 基线逐字节一致；
  `CMakeLists.txt`/`test/CMakeLists.txt`/`tools/CMakeLists.txt`、`tcp_transport.*` 不在 C0 66 文件基线内，
  本阶段未修改（mtime 均早于本阶段开始 02:54；见 `untouched_files.txt` 末行）。
- `verify_phase6_static.log`：C1（disk 25 sha256）PASS、A2/A3（61 API）PASS。
- 新增测试文件通过 `test/CMakeLists.txt` 的 `GLOB_RECURSE` 自动发现，未改任何 CMake。

## 4. 复跑命令

```bash
# 构建（WSL；测试目标由 GLOB 自动发现，新增文件后需 reconfigure）
wsl.exe -d Ubuntu -- bash -lc 'cd /mnt/c/Users/Administrator/Desktop/bustub-master \
  && cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  && ninja -C build-linux term_vote_lease_safety_test election_test prevote_test multi_node_test partition_test crash_matrix_smoke_test'

# 必跑目标（9 个：C5 新目标 + 5 个指定既有目标 + 3 个相关回归）
bash artifacts/ci/dir1_c5_term_lease/run_c5_term_lease.sh

# 扩展回归（受影响模块 11 个既有 target）
bash artifacts/ci/dir1_c5_term_lease/run_c5_regression.sh
# 运行期 setter / config / startup / SQL 读路径（4 个既有 target）
bash artifacts/ci/dir1_c5_term_lease/run_c5_regression2.sh

# 静态门禁
bash scripts/linux/verify_phase6.sh --static-only
bash scripts/linux/check_layers.sh
bash artifacts/ci/dir1_c5_term_lease/make_evidence.sh   # 重新生成 diff / 哈希证据
```

## 5. 回滚（失败回退）

```bash
# 1) 恢复本次改动前的 raft_node.*（备份在 %TEMP%\dir1_c5_backup）
cp "$TEMP/dir1_c5_backup/raft_node.h"  src/include/replication/raft_node.h
cp "$TEMP/dir1_c5_backup/raft_node.cpp" src/replication/raft_node.cpp
# 2) 删除新增测试
rm test/replica/term_vote_lease_safety_test.cpp
# 3) reconfigure（GLOB 发现测试文件）+ 重建受影响目标
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=RelWithDebInfo
ninja -C build-linux bustub election_test prevote_test multi_node_test partition_test crash_matrix_smoke_test
```

## 6. 残余风险 / 未做事项（诚实登记）

1. **A-1…A-4 的真崩（fork+`_exit(9)`）用例**属于 `test/recovery/crash_points_test.cpp` 的 C5 收口范围；
   本阶段只交付"探针 + 探针可触发/顺序正确"的确定性用例。探针默认 nullptr、生产零行为变化，
   可直接被 crash_points_test 复用（建议子进程钩子里 `_exit(9)`）。
2. `doc34` §6 的 A 类"状态"列与 C5 汇总仍待 C5 收口时回填（本阶段未改共享文档，避免与并行代理冲突）。
3. 本 build 环境未安装 `clang-format`（`format_check.sh` 明确 skipped），新增代码按现有风格手写；
   建议有 clang-format 的环境再 `clang-format -i` 复核。
4. 未跑 sanitizer（ASan/TSan/UBSan）全量：本阶段没有引入新锁/新线程，注入钩子默认关闭；
   建议 C5 收口时在 CI 的 sanitizer 构建里带上 `term_vote_lease_safety_test`。
5. lease 公式在 `startup::ValidateConfig`（RTT 余量 20ms）与 `RaftNode::LeaseConfigSafeLocked`
   （RTT 上界 = `heartbeat_ms`）两处口径不同：前者可能放行"node 侧拒绝开启"的临界配置，
   表现为 lease 静默关闭（安全但可用性下降）。本阶段未改该历史口径（属 config/startup 既有行为），
   仅在测试中分别锁定两层语义。
