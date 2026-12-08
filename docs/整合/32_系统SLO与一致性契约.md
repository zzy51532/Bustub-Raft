# 32 系统 SLO 与一致性契约（方向一 · C0 契约冻结）

> **文档编号**：32（方向一「正确性硬化」= 方向一；本文件是 C0 契约文档）。
> **状态**：**C0 已冻结**（2026-11-28，Asia/Shanghai）。后续 C1–C8 只能**按本契约改实现**，
> 不得悄悄改语义：任何 SLO 数值 / 不变量 I1–I14 / 读一致性档位的变更，必须**先改本文件**
> （升 `修订号`）并同步 [`34_崩溃矩阵与恢复语义.md`](34_崩溃矩阵与恢复语义.md) 与门禁测试。
> **性质**：描述**当前实现可验证的语义**（不是愿景）。凡未实现能力一律写进 §9「不承诺清单」，不得口语化夸大。
> **上游口径**：[`28_Phase6完成报告.md`](28_Phase6完成报告.md)（Phase 6 终态）、
> [`29_Phase7_P3_S3真实适配.md`](29_Phase7_P3_S3真实适配.md)（S3 真实适配边界）、
> [`30_Phase7_P4b_legacy退场与测试装配迁移.md`](30_Phase7_P4b_legacy退场与测试装配迁移.md)（legacy 退场）、
> [`31_Phase7_P4c_coverage.md`](31_Phase7_P4c_coverage.md)（54 target / 覆盖率门禁口径）。
> **代码锚点基线**：[`artifacts/rollback/dir1_c0_20261128/MANIFEST.md`](../../artifacts/rollback/dir1_c0_20261128/MANIFEST.md)
> （66 文件只读快照，校验 66/66 OK、恢复 dry-run 66/66 SAME）。
> **配套**：[`33_方向一正确性硬化方案.md`](33_方向一正确性硬化方案.md)（W1–W7 / C0–C8 落地）、
> [`34_崩溃矩阵与恢复语义.md`](34_崩溃矩阵与恢复语义.md)（P/F/S/I/A 崩溃点与恢复语义）。

> **最终状态回填（C8，2026-11-29，Asia/Shanghai）**：方向一 C0–C8 已执行完成，**最终数字以
> [`35_方向一正确性硬化完成报告.md`](35_方向一正确性硬化完成报告.md) 为准**：
> 63 个 CI target / 548 用例 / 18 个全量 CI 阶段（quick 10）；Linux/WSL 全量 CI **18/18 PASS**；
> ASan/TSan/UBSan 各 **63/63 target、0 marker**，Valgrind 0 error；coverage `src/replication` 行 **85.0%**
> （8282/9741，门禁 ≥83.7%）、新增 8 文件 90.5%、`src/bustub_replica` 77.3%、合并 **83.3%**；
> 28 个崩溃点 **25 真崩 + 3 等价覆盖**（P-4/P-5/F-5，见 [`34`](34_崩溃矩阵与恢复语义.md) §13.3）；
> **61 个兼容 API 与 wire/disk-25 字节格式未变**。
> 缺口处置：**G1/G2/G4/G11 已关闭**（C2/C3/C7），G8 仅做 CI 重试隔离（根因未消除）；
> **G3 / G5 / G6 / G7 / G9 / G10 仍未关闭**（`verify_dir1_slo.sh`、`/readyz` 统一、
> `recovery_e2e_test` 未按 33 原计划交付，见 35 §2/§7）。
> **C0 冻结的语义（SLO 数值 / I1–I14 / 读一致性档位）未被 C1–C8 修改**；r2 已回填 G11。
> **C8 只做验证**：全量/quick CI、Windows 构建+测试、静态门禁/e2e/崩溃 repeat/docs lint；
> **after 基线与回滚演练未产出**（见 doc35 §7 R35-13），回滚仍以 C0 基线为准。

**修订记录**

| 修订 | 日期 | 变更 | 作者 |
|---|---|---|---|
| r1 | 2026-11-28 | 首版冻结：SLO 表、写确认语义、RPO/RTO、读一致性、故障模型、I1–I14 | Agent `dir1-c0-contract` |
| r2 | 2026-11-29 | C3/C4 回填：§5.4 G11 已修复（`QueryReply.read_index` 回填 + 两步 follower 读链路有独立用例）；§2.3 SLO-C3/C6 证据更新；§9.2 G2/G11 状态更新。语义（读档位/不变量）未变 | Agent `dir1-c3-snapshot` |
| r3 | 2026-11-29 | **C8 收口回填**：头注增加"最终状态回填"（63 target / 548 用例 / 18 阶段、coverage 85.0%/83.3%、TSan 0、28 点 25 真崩+3 等价）；§9.2 缺口状态按 C1–C8 实测更新（G1/G2/G4/G11 关闭；G3/G5/G6/G7/G9/G10 未关闭；G8 仅隔离）；**SLO 数值 / I1–I14 / 读档位语义未变** | Agent `dir1-c8-docs` |

---

## 0. 结论速览（先看这 12 条）

1. **写确认（ACK）语义**：`Propose` 返回 `success=true` **当且仅当**：（a）接受时本节点是该 term 的 LEADER；
   （b）该条已 append 到 leader WAL 且**已 fsync**（组提交返回成功）；（c）**多数派**的 `match_index ≥ 该下标`
   且只提交**当前任期**条目；（d）commit 后**已在返回前把状态机 apply 到该下标**。四者缺一不可。
   代码锚点：[`raft_node.cpp`](../../src/replication/raft_node.cpp) `Propose` / `AdvanceCommitLocked` /
   `MajorityIndexLocked`；契约细则 §3。
2. **RPO＝0（已 ACK 的写）**：任何已 ACK 的写在**任一**节点上的"多数派持久副本"至少一份可恢复；
   `kill -9` / 掉电后重启，已 ACK 的写必须还在（测试 `DurabilityTest.AckSurvivesKillNine`、
   `DstTest.CrashedNodeRecoversCommittedEntries`、`verify_p5.sh` soak 的 `min commit ≥ acked` 断言）。
   **未 ACK 的写**最多丢"正在写的那一条"（`CrashMatrixTest.CrashBeforeFsyncLosesOnlyTheInFlightRecord`）。
3. **RPO 是分层的**（§4.1）：本地 WAL（0 / ≤1 条）、本地快照代（受快照周期影响，**默认无周期快照**）、
   对象存储旁路归档（`ArchiveCoordinator` 默认 `interval_ms=5000` + 最多 3 次重试）、跨地域（**不具备**）。
   **不能把"本地多数派 RPO=0"当成"异地容灾 RPO=0"**。
4. **RTO 是分层的**（§4.2）：leader kill -9 后选主**实测 474 ms**（[doc28](28_Phase6完成报告.md) §10.4 的
   `verify_p4.sh` 记录），上界 = `election_timeout` 的随机区间上沿（默认 `300 ms` → 上限约
   `2×300 + id×47` ms）+ 心跳/复制节奏；单节点重启恢复时间 ∝ **未打快照的 WAL 量**（无固定 SLA）；
   PITR/对象存储恢复是**手工工具链**（`tools/bustub-pitr` + `pitr_restore.sh`），分钟级，且只支持
   `--target-index`（**无 `--target-time`**，Phase 6 口径仍然成立）。
5. **读一致性分三档**（`SqlReadPolicy`，[`client_messages.h`](../../src/include/replication/client_messages.h)）：
   默认 `kLeaderReadIndex`（leader + 严格 ReadIndex，**可声称线性一致读**）；`kFollowerReadIndex`
   （follower 本地读 + `min_apply_index` 等待，**单调读 / 有界陈旧**，不是线性一致）；
   `kLeaderStale`（**显式陈旧读**，允许旧值）。lease 快路径默认**关闭**，且需满足
   `lease_duration + max_clock_drift + heartbeat < election_timeout`（默认 150+20+50=220 < 300，边界成立）。
6. **读的失败优于旧值**：严格 ReadIndex 等待状态机追平读点**最多 2 s**，超时/停机直接返回失败，
   **不返回可能过期的值**（`Query` 尾部注释与实现；`MultiNodeTest.ReadIndexRejectsStaleLeaderAfterPartition`）。
7. **故障模型**（§6）：crash-stop（`kill -9`／掉电）、网络分区/丢包/重排/延迟、消息可重复、
   磁盘 `fsync`/`rename` 语义成立且**半截写可被 CRC 检出**；**非**拜占庭、**不含**磁盘静默位翻转、
   不含跨机房 witness。**lease 读**额外依赖"时钟漂移有界"这一假设（安全边界见 §5.3）。
8. **I1–I14 是"必须永远为真"的 14 条不变量**（§7）：I1 Election Safety、I2 已提交不丢/Leader Completeness、
   I3 日志顺序（log 下标＝WAL 入队顺序）、I4 投票/任期先落盘再回复、I5 一任期一票、I6 leader append-only、
   I7 ACK 语义、I8 WAL 耐久边界、I9 Apply exactly-once（按 index）、I10 线性一致读、I11 follower 读边界、
   I12 快照标号＝内容时刻、I13 安装快照原子性、I14 生命周期与锁序。
   每条都有：陈述 / 代码锚点 / 现有测试 / 破坏后果 / 现有缺口。
9. **已有门禁**（可直接跑，均为只读）：`bash scripts/linux/ci.sh`（**63 target / 18 阶段 / 548 用例**，
   C8 实测；方向一前为 54/16/438，[doc31](31_Phase7_P4c_coverage.md) §7）、
   `bash scripts/linux/verify_phase6.sh --static-only`（A2/A3 61 API、C1 disk 25 文件哈希）、
   `python3 scripts/lint_docs.py`（**73 文件**）。C8 覆盖率：`src/replication` 行 **85.0%**
   （门禁 83.7%；C8 复跑 85.1%）、新增 8 文件 **90.5%**（门禁 80%）、合并 83.3%。
   **方向一未交付** `verify_dir1.sh` / `verify_dir1_slo.sh`：静态检查以 `ci.sh` 的 `crash matrix gate`
   阶段落地，SLO 脚本未建（见 §9.2 G3/G6 与 doc35 §3）。
10. **SLO 的诚实边界**（§9）：可以声称"单集群内、crash-stop 模型下、已 ACK 不丢 + 线性一致读（默认档）"；
    **不能**声称"S3/OSS 可用"（默认 OFF；ON 需外部 SDK，`29_...md` §7 明确 aws-sdk 运行时未验证）、
    "自动异地备份/秒级 RPO/任意时间点 PITR"、"零 flake"（Windows `replica_sql_e2e_test` 1/3 绿、
    `cluster_faults_test` 既有时序 flake）、"业务连续性/多活"。
11. **SLO 必须可观测**：`/metrics` 已有 `raft_*` / `sql_*` / `wal_*` 指标（§8.2 给最小集），
    `/healthz` 恒 200（**只表示进程活着**），`/readyz` 的语义**按入口不同**（Builder 路径看 SQL fence；
    `replicationd` 看 `LeaderId() >= 0`）——**不能拿 `/healthz` 当"可服务"**。
12. **本契约的验证方式**：崩溃点逐条映射到 [`34_...md`](34_崩溃矩阵与恢复语义.md) 的测试名；
    SLO 逐条映射到 §8.3 的命令/脚本。**没有测试名的 SLO 条目视为未验证**，C1–C8 补测前不得对外引用。

---

## 1. 范围、术语与证据分级

### 1.1 系统边界（本文讨论的对象）

```text
客户端（raftctl / bustub-sql-client / 嵌入式调用方）
   │  TCP（长度前缀帧；Raft RPC + SQL RPC）
   ▼
ReplicaApp（生命周期状态机 kReady→kStarting→kRunning→kStopping→kStopped/kFailed）
   └─ ReplicaServer（61 条兼容 API，Facade）
        └─ RaftNode（Raft 状态唯一所有者 + 唯一 Raft 锁 latch_）
             ├─ LogStore（内存日志，下标从 1 起；快照后 base_index）
             ├─ WalStorage（WalFile 单文件 / WalLog 分段 WAL；WALR 记录 + WLS1 段头 + CURRENT）
             ├─ WalWriter（组提交：一次 write + 一次 fsync 服务一波任务）
             ├─ HardState（HST1 20B：term/voted_for；tmp→fsync→rename→fsync dir）
             ├─ SnapshotFile（v1 日志前缀）/ SnapshotStore（v2 世代目录 snap-<i>/{MANIFEST,state.bin}）
             ├─ SnapshotService（take/send/install；restore→publish→install_base）
             └─ StateMachineHost（KV / SQL 状态机；Apply/Query/Serialize/Restore）
   └─ 旁路（不进数据面）：ReplicaArchiveService + ArchiveCoordinator（快照/WAL → 对象存储 file://）
```

**不在范围**：BusTub 单机执行引擎的 SQL 正确性（由 `sql_*_test` 另行覆盖）、真实 S3/OSS API 语义、
多集群/多地域复制、事务跨节点 2PC、客户端 SDK 语义。

### 1.2 术语（本文统一口径，避免与既有文档漂移）

| 术语 | 定义（本文口径） |
|---|---|
| **持久（durable）** | `fsync` 已返回成功，数据在**该节点的磁盘**上；崩溃后可恢复。未 fsync 的内存/页缓存内容**不算**。 |
| **已复制** | follower 的 WAL `fsync` 成功且 leader 收到该 follower 的成功回包（`term == 当前 term && success`）。 |
| **已提交（committed）** | leader 的 `commit_index ≥ index`，且该条目**由当前任期多数派持久复制**（`AdvanceCommitIndex` 只提交当前 term 条目）。 |
| **已应用（applied）** | 状态机 `last_applied ≥ index`；对 SQL 状态机即"该 SQL 已在本地执行"。 |
| **ACK** | 客户端收到 `ProposeReply.success == true`（或 SQL `SqlReply.success == true`）。 |
| **RPO** | 故障后允许丢失的**已 ACK** 写入量；本文 RPO=0 指"已 ACK 不丢"。 |
| **RTO** | 从故障发生到**重新可服务**（能成功 ACK 新写 / 返回一致读）的时间上界。 |
| **线性一致读** | 读操作在其调用与返回之间的某一时刻生效，且能看到该时刻之前所有已完成的写。 |
| **单调读 / 有界陈旧** | 读不会看到"比之前看到的更旧"的状态；允许落后 ≤ 一个读点/复制延迟。 |
| **crash-stop** | 进程/机器在任意时刻整体停止（`kill -9`、掉电），不产生"半个节点继续跑"的分裂行为。 |
| **torn write** | 一次写只落盘了一部分（半条记录/半个页），可由 CRC 检出并截断/拒绝。 |

### 1.3 证据分级（本文每条结论都标注）

| 级别 | 含义 | 示例 |
|---|---|---|
| **E1 代码锚点** | 实现里可直接指认的位置/返回值语义 | `raft_node.cpp` `Propose` 的 `commit_index_ >= reply.index` 判定 |
| **E2 单元/集成测试** | `test/**` 里可执行用例名 | `CrashMatrixTest.CrashAfterFsyncKeepsTheRecord` |
| **E3 实测脚本** | `scripts/linux/*.sh` 的判据与实测输出 | `verify_p4.sh` 记录 "new leader in 474ms after kill -9" |
| **E4 上游文档** | 已交付报告里的数字（本文引用时注明文档与章节） | [doc28](28_Phase6完成报告.md) §10.4 |

> 原则上：**SLO 条目至少要有 E1+E2**；只有 E4 的条目在 §9 标为"仅文档口径，未重测"。

---

## 2. SLO 总表（服务等级目标）

> 全部为**单集群**口径；N=3 为默认部署（`peers` 3 副本），N=5 为已验证上限（[`multi_node_test.cpp`](../../test/recovery/multi_node_test.cpp)）。
> "当前状态"列：✅ 有测试/实测；⚠️ 部分覆盖；❌ 未覆盖（C1–C8 补）。

### 2.1 可用性 / 耐久性

| # | SLO | 目标 | 当前状态 / 证据 |
|---|---|---|---|
| SLO-A1 | 已 ACK 写不丢（N=3，1 节点 crash-stop） | RPO = 0 | ✅ `DurabilityTest.AckSurvivesKillNine`、`DstTest.CrashedNodeRecoversCommittedEntries`、`verify_p5.sh`（soak 内 `min commit ≥ acked`，45 s 追平窗口） |
| SLO-A2 | 写可用性（N=3） | 容忍 1 节点故障仍可写；2 节点故障**不可写**（多数派丢失） | ✅ `MultiNodeTest.FiveNodesTolerateTwoFollowerFailures`、`FiveNodesLoseQuorumWithoutThree`、`PartitionTest.MinorityCannotCommit` |
| SLO-A3 | 读可用性（N=3） | 容忍 1 节点故障；无 leader 时严格读失败（不返回旧值） | ✅ `MultiNodeTest.ReadIndexRejectsStaleLeaderAfterPartition`、`LinearizabilityTest.StaleReadIsRejected` |
| SLO-A4 | 崩溃后可恢复 | 任意时间点 crash-stop 后，只要磁盘可读，节点**能重启恢复**（最坏丢 1 条未 fsync 记录，不得拒绝启动） | ⚠️ WAL 半截/CRC 有测试（`WalLogTest.TornTailIsTruncated`、`WalFileTest.TruncatedTailIsDropped`）；**Propose/Snapshot/Install/Apply 窗口见 [doc34](34_崩溃矩阵与恢复语义.md) 的未覆盖点** |
| SLO-A5 | 拒绝带着损坏日志启动 | 中段 CRC 损坏 / 快照比 WAL 回收点还旧 → **拒绝启动**（fail-fast，不静默丢数据） | ✅ `WalLogTest.CorruptMiddleSegmentIsRejected`、`WalLogTest.RecoveryRejectsSnapshotOlderThanCompactedWal`、`FaultInjectionTest.RecoverFailureRefusesToStart` |
| SLO-A6 | 进程活性健康 | `/healthz` 200；`/readyz` 语义见 §8.2 | ⚠️ 端点语义有测试（`MetricsTest.HttpEndpointsAndCounters`，但用的是**测试内自建路由**）；**生产装配**（Builder 的 fence 判定 / `replicationd` 的 leader 判定）无端到端测试（G3） |

### 2.2 延迟 / 吞吐（服务级，非微基准）

| # | SLO | 目标（契约值） | 当前状态 / 证据 |
|---|---|---|---|
| SLO-L1 | 写 ACK 延迟（3 节点、无故障、小 payload） | 正常路径 p50 由组提交 + 心跳节奏决定；**上界 = 10 s**（`Propose` 等待提交的硬 deadline），超时返回失败 | ✅ 代码硬 deadline 10 s（E1）；延迟直方图 `raft_propose_latency_seconds` / `raft_wal_append_seconds`；❌ **无 p50/p99 门槛测试**（C7 补） |
| SLO-L2 | 严格读延迟 | 上界 = 2 s（等待 `LastApplied ≥ read_index` 的 deadline）；超时失败 | ✅ E1 + `Query` 实现；❌ 无延迟门槛测试（C7 补） |
| SLO-L3 | leader 故障切换时间（RTO 主体） | ≤ `2×election_timeout + (n-1)×47 ms` + 投票往返 + no-op 提交（默认 N=3 时选主窗口 ≈ 694 ms，取整 ≈ 700 ms；另有 RaftLoop 10 ms 轮询与 no-op 提交开销）；**实测 474 ms** | ✅ E3 + [doc28](28_Phase6完成报告.md) §10.4（`verify_p4.sh` 输出 "new leader in 474ms after kill -9"） |
| SLO-L4 | 节点重启恢复时间 | 与"未快照 WAL 量 + 快照大小"成正比；**默认配置下无自动快照（`snapshot_interval_ms=0`），运维必须显式开启**，否则 RTO 随写量线性增长 | ⚠️ E1（`snapshot_interval_ms` 默认 0；只有 `replicationd` 有周期快照线程，`ReplicaApp`/`Builder` 无）；❌ 无 RTO 门槛脚本（C7 补） |
| SLO-L5 | 组提交 fsync 合并 | 并发越高 fsync 次数越少；`wal_fsync_total` / `WalFsyncCount()` 可观测 | ✅ `WalFileTest.GroupCommitBatchesFsyncs` |
| SLO-L6 | 资源上限（soak） | 20 s soak：RSS ≤ 512 MB、线程 ≤ 200；实测 RSS 5512 KB / 8 threads | ✅ E3 `verify_p5.sh` 断言 + [doc28](28_Phase6完成报告.md) §10.4 |

### 2.3 一致性

| # | SLO | 目标 | 当前状态 / 证据 |
|---|---|---|---|
| SLO-C1 | 线性一致读（默认档 `kLeaderReadIndex`） | leader + 严格 ReadIndex + no-op 已提交 + 状态机追平读点 | ✅ `MultiNodeTest.ReadIndexRequiresCurrentTermAck`、`LeaderNoopCommitsBeforeRead`、`LinearizabilityTest.*`、`ClusterFaultsTest.RealClusterHistoryIsLinearizableUnderFaults` |
| SLO-C2 | lease 快路径安全 | 仅当 `lease_duration + drift + heartbeat < election_timeout` 才允许开启；运行期改配置会**同步关闭** lease | ✅ `MultiNodeTest.LeaseRejectsUnsafeConfig`、`LeaseReadFastPathAndPartitionFallback`；代码 `LeaseConfigSafeLocked` / `RevalidateLeaseLocked` |
| SLO-C3 | follower 读 | 必须显式策略；带 `min_apply_index` 时至少看到该读点，否则 `stale=true`；**不声称线性一致** | ✅ 实现完整（`sql_replica_service.cpp`）；C3 已补独立用例 `QueryReadIndexTest.FollowerTwoStepReadWaitsForLeaderReadIndex`（读点来自 leader、follower 等待/`not_ready`/`stale` 三态）与 `FollowerReadWithoutMinApplyIndexIsStale`；既有 SQL e2e 仍覆盖（POSIX） |
| SLO-C4 | Apply exactly-once | 非幂等状态机下也不重复生效；按 index 顺序 | ✅ `RaftP0RegressionTest.ConcurrentProposeAppliesExactlyOnce`、`ConcurrentSnapshotMatchesNonIdempotentState`、`SqlStateMachineTest.DuplicateApplyIsIdempotent` |
| SLO-C5 | 快照 = 某下标完整状态 | 标号与序列化内容同一时刻；非幂等状态机恢复后正确 | ✅ `RaftP0RegressionTest.ConcurrentSnapshotMatchesNonIdempotentState`、`SnapshotStateTest.AppliesCommittedEntriesAndSnapshotsThenRecovers` |
| SLO-C6 | 安装快照不破坏已提交数据 | install 失败/中断不得丢已 ACK 日志；重启后 base 自洽；restore 后 WAL reset 失败必须 fence（重启前不可继续服务） | ✅ `ChunkedSnapshotTest.RestoreFailureDoesNotPublishSnapshotAndSurvivesRestart`、`FaultInjectionTest.InstallChunkWalResetFailureIsReportedAndSurvivesRestart`、`SnapshotTest.InstallSnapshotRestoresFreshFollower`；C3/C4 新增 `InstallAtomicityTest.InstallBaseFailureFencesNodeUntilRestart`、`CrashAfterPublishBeforeInstallBaseRecoversConsistently`、`CrashMidWalResetDuringInstallBaseRecoversConsistently`、`CrashV1InstallAfterResetBeforeWalReset` |

### 2.4 备份 / 恢复（旁路能力，不是在线 SLA）

| # | SLO | 目标 | 当前状态 / 证据 |
|---|---|---|---|
| SLO-B1 | 本地 PITR（`--target-index`） | 恢复到指定 index 的精确状态；term 不回退 | ✅ Python e2e 15 例 + C++ `bustub-pitr-test` 18 例（[doc31](31_Phase7_P4c_coverage.md) §2 / §7）；`pitr_test.py` 在 CI `p6 pitr e2e` 阶段跑 |
| SLO-B2 | 对象存储归档 | `file://` 本地目录：快照代 + WAL 段上传、幂等、校验；默认后台 `interval=5000 ms` | ⚠️ 功能有测试（`snapshot_archiver_test` / `wal_archive_test` / `archive_coordinator_test`）；**运维级 SLO（归档延迟/落后量）未定义未测试**（C7 补） |
| SLO-B3 | 真实 S3/OSS | **不在承诺范围**：默认 `BUSTUB_ENABLE_S3=OFF`；ON 需外部 SDK，且 aws-sdk-cpp 运行时未验证（[doc29](29_Phase7_P3_S3真实适配.md) §7） | ❌ 不可声称 |
| SLO-B4 | 备份恢复演练 | 恢复流程有 dry-run / e2e；**无定期演练自动化** | ⚠️ `verify_backup.sh` 在线备份闭环；[`artifacts/rollback/dir1_c0_20261128/DRYRUN.log`](../../artifacts/rollback/dir1_c0_20261128/DRYRUN.log) 回滚 dry-run |

---

## 3. 写确认语义（Write Acknowledgment Contract）

> 本节是**对外契约**：客户端只应依赖 §3.1 的四条判定；所有实现细节都必须能推出这四条。

### 3.1 ACK 的充要条件（`Propose` 路径）

一次 `Propose(payload, lsn)` 返回 `success=true`，**当且仅当**以下四件事同时成立：

| # | 条件 | 代码锚点 | 失败时的返回值 |
|---|---|---|---|
| W1 | 接受请求时本节点是**该 term 的 LEADER** | `Propose` 在 `latch_` 内检查 `RoleValue() != Leader → return` | `success=false` + `leader_id`（供重定向）+ `term` |
| W2 | 该条已 append 到内存日志**且 leader WAL 已 fsync 成功** | `log_append_latch_` 覆盖 `log_.Append` + `wal_writer->Append`；失败时 `TruncateFrom` 回滚内存日志并把 `match/next` 夹回，`reply.index = 0` | `success=false`；**该条不算存在**（`Propose` 返回的 `index=0`） |
| W3 | **多数派** `match_index ≥ index`，且**只提交当前任期**条目 | `MajorityIndexLocked()`（self 进度取 `min(log_.LastIndex(), persisted_index_)`）+ `AdvanceCommitIndex`（扫描 `term == current_term`） | 等待最多 **10 s** 后 `success=false` |
| W4 | 返回前状态机已 apply 到该下标 | `Propose` 的 `committed` 分支先 `ApplyCommitted()` 再 `return reply` | 若 apply 抛错/被跳过：返回失败（当前实现里 `ApplyCommitted` 为 void，异常路径见 §9 缺口 G1） |

**推论（必须写进对外文档）**：

- **ACK ⇒ 数据在多数派磁盘上**（W2+W3）：这是 RPO=0 的来源，不是"leader 落盘就算"。
- **ACK ⇒ 本节点状态机已可见**（W4）：客户端 A 写成功后，**在同一个 leader 上**用严格读能读到；但
  **follower 上不保证**（follower 的 apply 是异步的，见 §5.4）。
- **无 ACK ≠ 未提交**：10 s 超时只说明"leader 在这段时间内没观察到多数派提交"，**该写之后仍可能被提交**
  （例如网络恢复）。因此**重试必须幂等**（§3.3）。
- **失败回复里的 `index` 不可信**：W2 失败时 `index=0`；超时失败时 `index>0` 但未提交，不可用于对账。

### 3.2 分阶段状态机（一次写在磁盘/内存/状态机上的 5 步）

```text
[1] log_append_latch_ 内：log_.Append(entry)            ← 内存日志（index 已定序）
[2] 同锁内（锁外执行）：wal_writer->Append(entry)          ← 组提交：write + fsync
        fsync 返回成功 → 记录 persisted_index_ = max(..., index)
[3] ReplicateOnce()（raft 线程/Propose 线程）→ 多数派 match_index 推进
[4] AdvanceCommitLocked()：candidate → 只认 current_term 条目 → commit_index_ 推进
[5] ApplyCommitted()：apply_mutex_ 串行；ApplyBatch 在 latch_ 外；写回 last_applied_
        → Propose 返回 success=true
```

每一步的崩溃语义见 [`34_崩溃矩阵与恢复语义.md`](34_崩溃矩阵与恢复语义.md) 的 **P-1…P-6**。
**契约要求**：只有 [2] 成功才允许进入 [3]；[4] 不得在 [2] 之前；[5] 在 [4] 之后（顺序单调）。

### 3.3 SQL 写路径（上层，一次调用 = 一次 Propose + 一次本地执行）

`bustub-sql-client` / `ReplicaApp::RunWrite` 的写路径：

1. 生成 `SqlCommand{origin_node, request_id (单调递增), sql}`，编码为 payload；
2. `Propose(payload)` → 走 §3.1 四条件；
3. ACK 后 leader 本地 `ExecuteLeaderSql(command)`（带 `request_id` 去重缓存），把结果回给客户端。

**幂等契约（重试安全）**：

- 同一 `(client_id, request_id)` **重复提交**到同一 leader 时，状态机用已执行缓存返回**同一结果**，
  不会二次执行（`SqlStateMachineTest.LeaderDuplicateRequestUsesExecutedCache`、
  `DuplicateApplyIsIdempotent`；follower 侧 apply 侧同样去重）；
- `request_id` 必须**由客户端持久化并单调**，跨客户端/跨 leader 更换不保证去重（缓存是每节点状态机内的，
  通过 Raft 日志复制，重启后从快照恢复仍保留 —— `SqlStateMachineTest.SnapshotRestoreKeepsRequestDedup`）；
- 因此：**客户端超时重试 = 安全**（可能重复返回同一结果，不会重复改数据）；**换 request_id 重试 = 不保证**。

### 3.4 各入口的"可声称什么"

| 入口 | ACK 语义 | 可声称 | 不可声称 |
|---|---|---|---|
| `Propose`（Raft 原生，`raftctl --propose`） | §3.1 四条件 | 已提交、可恢复、leader 可见 | 所有 follower 已 apply；跨节点读立刻可见 |
| SQL 写（`bustub-sql-client` / `RunWrite`） | Propose ACK + 本地执行成功 | 同上 + 本 leader 可读回 + 重试幂等（同 request_id） | "事务在集群范围原子提交"（事务是单机状态机语义 + 复制，不是 2PC） |
| `take-snapshot`（`raftctl` / `replicationd` 周期线程） | 返回快照 index；失败返回 -1/0 | 快照代已发布（或幂等早退） | "快照一定包含最新写入"（只到 last_applied） |
| 归档 `ArchiveNow()` / `ArchiveCoordinator` | 返回 bool；幂等 | 已归档/已是最新 | "归档完成 = 备份可恢复"（需 Verify/Fetch + PITR 演练） |

### 3.5 单节点特例（N=1）

- `LogSize()==1` 时 `MajorityIndexLocked` 直接返回 `LastIndex`（单节点自己就是多数派）；
- 但 **commit 前必须 fsync**：`persisted_index_` 是 self 进度的上限（`min(LastIndex, persisted_index_)`），
  否则会"内存提交、崩溃丢"——由 `RaftP0RegressionTest.SingleNodeCommitRequiresFsync` 锁定；
- N=1 不具备容错：**RPO=0 依赖单盘 fsync**，磁盘故障即丢（不在 crash-stop 容错范围）。

---

## 4. RPO / RTO（分层契约）

### 4.1 RPO 分层

| 层 | 数据 | RPO | 依据 / 现状 |
|---|---|---|---|
| L0 本地 WAL（每个副本） | 已 ACK 写 | **0**（多数派已 fsync） | §3.1 W2/W3；`CrashMatrixTest.CrashAfterFsyncKeepsTheRecord`、`DurabilityTest.AckSurvivesKillNine` |
| L0' 本地 WAL（未 ACK 写） | 正在写/未确认 | **≤ 1 条**（fsync 前的当前记录可丢） | `CrashMatrixTest.CrashBeforeFsyncLosesOnlyTheInFlightRecord` |
| L1 本地快照代 | 状态机状态 | 受快照周期影响；**WAL 未回收前可重放**（RPO 仍 0）；WAL 回收后以快照为准 | `SnapshotStore` 保留最近 2 代；`replicationd --snapshot-interval-ms` 默认 **0（关）** |
| L2 对象存储归档（`file://`） | 快照代 + 封存 WAL 段 | 归档延迟 = `ArchiveCoordinator.interval_ms`（默认 5000 ms）+ 上传时间；**未配置对象存储 = 不提供该层** | `archive_coordinator.h` 契约；`archive_state.json` 跨重启续传 |
| L3 跨地域 / 异地副本 | — | **不具备**（无 witness、无跨机房配置） | §9 不承诺 |

**关键区分（必须在对外材料里写清）**：

- "RPO=0" 指的是 **L0 本地多数派**；它要求 **≥ 多数派节点不同时损坏**（N=3 容忍 1 个）。
- L2 的 RPO 是"**备份系统的 RPO**"（可能丢最近一个归档周期内的写入），与 L0 不是一回事。
- 快照周期关闭时（默认），**重启 RTO 会随 WAL 增长而变长**，但 **RPO 不受影响**（WAL 还在）。

### 4.2 RTO 分层

| 场景 | RTO 口径 | 上界/实测 | 证据 |
|---|---|---|---|
| leader `kill -9`（集群仍有多数派） | 新 leader 选出 + 可服务 | 上界 ≈ `2×election_timeout + (n-1)×47 ms` + 投票往返 + no-op 提交（默认 N=3 时选主窗口 ≈ 694 ms，取整 ≈ 700 ms）；**实测 474 ms** | E3 : `verify_p4.sh`；[doc28](28_Phase6完成报告.md) §10.4 |
| 少数派节点崩溃后重启 | 该节点重新追上日志（不影响集群可写） | **不设 SLA**；追平时间 ∝ 落后量；soak 判据 45 s 内 | E3 : `verify_p5.sh`（`wait_log ... 45000`） |
| 单节点重启恢复（进程重启，磁盘完好） | 从快照 + WAL 尾部恢复 | ∝ 快照加载 + 未快照 WAL 重放；**无固定 SLA** | E1 : `RecoverFromWal`；E2 : `SnapshotStateTest.ReplaysWalTailAfterSnapshotOnRecovery` |
| 整集群冷启动 | 先启动的节点等待多数派 | 取决于启动编排（`replicationd` 手工/脚本拉起） | E3 : `verify_p4.sh` / `verify_p5.sh` 启动流程 |
| PITR 本地恢复（`--target-index`） | 生成恢复目录 + 启动节点查询 | **分钟级手工流程**（工具链，不在 CI 的即时性范围） | E2/E3 : `pitr_test.py` 15 例、`bustub-pitr-test` 18 例 |
| 对象存储 → 本地 → PITR | 同上 + Fetch | 分钟级；`FetchSnapshot/FetchWal` 有 C++ API 与 CLI（`tools/bustub-pitr`） | [doc31](31_Phase7_P4c_coverage.md)、`tools/bustub-pitr/README.md` |
| 归档重建（远端丢了） | 从本地重新上传 | 一轮 `ArchiveNow()` / 一次周期扫描 | E2 : `archive_coordinator_test` 幂等/重试用例 |

**RTO 的不承诺**：没有"秒级异地切换"、没有"自动故障转移编排"（leader 由 Raft 选举，但**流量切换**
需要客户端/网关自行按 `leader_id` 重定向；本仓不提供 VIP/DNS 切换组件）。

### 4.3 怎么测（方法固化，C7 落地为脚本）

1. **RPO 测试**：`verify_p5.sh` soak——持续 propose，周期性 `kill -9` + 重启，最终断言
   `min(commit) ≥ acked`（已 ACK 的全部被至少一个副本提交）且所有副本 `log ≥ acked`。
2. **RTO 测试**：`verify_p4.sh`——`kill -9` leader 后记录 "new leader in Xms"；可加阈值断言
   （建议 C7 设 `X ≤ 2000 ms`，取实测 474 ms 的 4 倍余量，避免 flake）。
3. **崩溃窗口测试**：见 [doc34](34_崩溃矩阵与恢复语义.md)；C5 用 `fork + _exit` 在注入点真崩。
4. **读一致性测试**：`linearizability_test` 的 history 校验 + `cluster_faults_test` 真实集群；
   注意 `cluster_faults_test` 有既有时序 flake（[doc31](31_Phase7_P4c_coverage.md) §9.3），**不能单跑一次就判绿**。

---

## 5. 读一致性契约

### 5.1 三种读档位（`SqlReadPolicy`）

| 档位 | 语义 | 实现路径 | 一致性等级 | 默认 |
|---|---|---|---|---|
| `kLeaderReadIndex = 0` | leader + 严格 ReadIndex；状态机追平读点后读 | `SqlReplicaService` → `consensus_->Query()` → `RaftNode::Query` | **线性一致**（在 leader 可用且多数派确认的前提下） | ✅ 默认 |
| `kFollowerReadIndex = 2` | follower 本地读；可选 `min_apply_index` 等待 | follower 侧等待 `LastApplied ≥ min_apply_index`（最多 2 s），再 `ExecuteLocalSql` | **单调读 / 有界陈旧**（≤ 读点之后的提交） | 需显式开启 |
| `kLeaderStale = 1` | leader 本地直接读，**显式允许旧值** | `ExecuteLocalSql`，回复 `stale=true` | **最终一致（显式陈旧）** | 需显式 `--stale-read` |
| lease 快路径（默认关闭） | leader 本地读，不发 ReadIndex RPC | `Query` 内 `lease_fast` 分支 | 线性一致（依赖 lease 安全边界 §5.3） | 需显式开启（`replicationd --lease-read` 或嵌入式 `ReplicaConfig.lease_read`）且配置合法 |

### 5.2 线性一致读的充要条件（`kLeaderReadIndex`，严格 ReadIndex）

`Query` 返回 `success=true` **当且仅当**：

| # | 条件 | 代码锚点 |
|---|---|---|
| R1 | 本节点是 LEADER | `Query` 内 `RoleValue() != Leader → return`（`success=false`），并带 `leader_id` 供重定向 |
| R2 | **当前任期已提交过条目**（no-op 已提交） | `if (!current_term_committed_) return;` —— 防止 `commit_index` 不含上一任期已提交条目 |
| R3 | 客户端带来的 `term` 更高时先统一降级 | `StepDownLocked(request.term, -1)` |
| R4 | 非 lease 路径：向**多数派**发一轮空 AppendEntries，ack 条件 = `reply.term == term && reply.success` | `acks` 统计 + `QuorumAckedInCurrentTermLocked` |
| R5 | 读点 = 多数派确认**之后**重新读取的 `commit_index`（不是 follower 回包的下标） | `read_index = commit_index_` |
| R6 | 状态机 `LastApplied ≥ read_index`；最多等 **2 s**，超时/停机**返回失败** | `Query` 尾部等待循环 |

**必须强调（R-INV-12 的历史争议点）**：ReadIndex 心跳用的是**任期探针**——`prev_log_index` 用 leader
末尾、`leader_commit` 用当前 commit；日志落后的 follower 会回 `success=false` **不算 ack**，
所以"多数派承认本 term 的领导权"≠"多数派都有读点"。**读点永远取 leader 自己的 `commit_index`**。

### 5.3 lease 快路径的安全边界

- 开启条件（缺一不可）：`lease_duration_ms + max_clock_drift_ms + heartbeat_ms < election_timeout_ms`
  （严格小于；RTT 上界取心跳周期）；`role == LEADER`；`current_term_committed_ == true`；
  `lease_term_ == current_term`；`now < lease_expiry_`。
- 运行时：`SetLeaseReadEnabled(true)` 在边界不满足时**拒绝开启**并告警；改小 `election_timeout` 等
  会**同步关闭** lease（`RevalidateLeaseLocked`）；`LeaseValid()` 每次校验边界。
- 默认配置自检：`150 + 20 + 50 = 220 < 300` ✅（`config.h` 默认值；N 节点另有 `id×47 ms` 选举偏置）。
- 假设：**节点间时钟漂移有界且 ≤ `max_clock_drift_ms`**。超过该假设时 lease 读**可能返回旧值**——这是
  故障模型之外（§6.2），**不能声称"时钟任意跳变下仍线性一致"**。

### 5.4 follower 读的具体协议（客户端视角）

`bustub-sql-client` 的 follower 读是"**先取读点，再去 follower 读**"两步（不是盲读）：

```text
[1] 向 leader 发 request_read_index=true 的 SQL 请求
      → SqlReplicaService 调 consensus_->Query()（严格 ReadIndex）→ 得到 read_index
[2] 向任意 follower 发 read_policy=kFollowerReadIndex + min_apply_index=read_index
      → follower 等 LastApplied ≥ read_index（最多 2s）
      → 超时回 not_ready=true（客户端 50ms 后退避重试）
      → 满足后本地 ExecuteLocalSql，返回 applied_index
```

**保证（设计意图）**：读结果 ≥ 步骤 [1] 的读点（**单调读**，不会读到比 leader 那一刻更旧的提交）。
**不保证**：步骤 [1] 之后到 [2] 之间 leader 新提交的写能看到（**有界陈旧**）。
**禁止**：把 `kFollowerReadIndex` 的结果当成"最新数据"对外承诺；`stale=true` 的回复必须被上层识别。

> ✅ **G11 已修复（C3，2026-11-29）**：`RaftNode::Query` 成功路径现在回填
> `reply.read_index = read_index`（= 多数派确认之后重新读取的 `commit_index`；失败路径保持 -1，
> 不泄漏旧读点）。`QueryReply.read_index` 是 wire **已有**字段（`tcp_transport.cpp` 编解码早已
> 包含它），修复**不改 wire 字节格式**、不改 61 API。
> **独立证据**：`test/replica/query_read_index_test.cpp`
>   - `QueryReadIndexTest.QueryReplyExposesReadIndex`（修复前必红：实测 `read_index=-1`；修复后 == commit_index）；
>   - `QueryReadIndexTest.QueryFailureKeepsReadIndexUnset`（失败路径 -1）；
>   - `QueryReadIndexTest.LeaderReadIndexRequestCarriesReadIndex`（两步读第 1 步）；
>   - `QueryReadIndexTest.FollowerTwoStepReadWaitsForLeaderReadIndex`（第 2 步等待/追平/`read_index == min_apply_index`）；
>   - `QueryReadIndexTest.FollowerReadWithoutMinApplyIndexIsStale`（`min_apply_index=0` 必须 `stale=true`）。
> 现在客户端两步 follower 读恢复为"**至少看到 leader 那一刻的读点**"（单调读，有界陈旧），
> 不再退化成不等待的陈旧读；**仍然不是**线性一致读。

### 5.5 本地读（`ReplicaApp::RunRead` / `Run` 的只读语句）——**不是集群一致读**

- `ReplicaApp::RunRead` 直接 `deps_.sql_state_machine->ExecuteLocalSql(statement)`，
  **不取 ReadIndex、不检查 leader**；`Run()` 的 `--read` 语义是"在本进程所连节点上执行"。
- 因此：**只能用于调试/单节点/可接受陈旧的场景**；对外 SLO 一律走 `bustub-sql-client`
  的 `kLeaderReadIndex` 或 follower 两步协议。
- 本条是**读一致性契约的一部分**：任何文档/答辩材料**不得**把 `RunRead` 描述成"集群一致读"。

---

## 6. 故障模型（Failure Model）

### 6.1 模型内（必须能容忍 / 必须行为正确）

| 维度 | 假设 | 系统行为 |
|---|---|---|
| 节点故障 | **crash-stop**：任意时刻整体停止（`kill -9`、掉电、容器被杀） | 重启后按快照 + WAL 恢复；多数派存活即可继续服务 |
| 消息 | 可丢、可重排、可重复、可延迟；单连接断开 | 幂等重试；重复/旧包由 term/success 判定丢弃（I4/I10） |
| 网络 | 可分区（少量/多数派）；分区恢复后可用 | 少数派不能提交（`PartitionTest.MinorityCannotCommit`）；恢复后追平 |
| 磁盘 | `fsync` 返回后数据持久；`rename` 原子；**半截写会产生可检出的坏记录** | WAL 尾部截断 / CRC 拒收（`WalLogTest.TornTailIsTruncated`）；hard state/快照 tmp+rename 原子发布 |
| 时钟 | 单调时钟用于超时；**lease 读额外要求漂移 ≤ `max_clock_drift_ms`** | 超时用 `steady_clock`；lease 边界不满足则关闭快路径 |
| 并发 | 多客户端并发写；多 worker 线程 | `log_append_latch_` 定序 log 与 WAL；`apply_mutex_` 串行 apply；单 Raft 锁 |

### 6.2 模型外（**不承诺**，出现即视为"需要人工介入的事故"）

1. **盘上数据静默损坏/位翻转**：CRC 能检出"半截/损坏"，但**不提供**纠删码/多副本校验修复；
   检出后的行为是**拒绝启动**（fail-fast）而不是自动修复。
2. **持久化介质撒谎**（fsync 返回但没落盘）：超出本系统能力，属"存储不可信"。
3. **拜占庭节点**（伪造日志/回包、恶意客户端）：协议层无签名/无认证（除可选 auth token 的 RPC 层），
   不在容错范围。
4. **集群配置错误**（peers 配错、端口冲突、双集群混跑）：靠启动校验（`ValidateConfig`）尽力拦截，
   但**不保证**；`peers` 与 `peer_hosts` 下标一致性等由 startup 检查。
5. **多数派同时永久损坏**：N=3 丢 2 个、N=5 丢 3 个 → 数据不可用（这是 Raft 的边界，不是 bug）。
6. **跨机房强一致/witness**：没有配置 witness，两机房分区时**只有多数派侧可服务**。
7. **时钟大幅跳变**（NTP 步进超过 `max_clock_drift_ms`）时的 lease 读：可能返回旧值（§5.3）。
8. **进程"半死"**（JVM 式长时间 STW/线程饿死但 TCP 仍通）：靠心跳/选举超时兜底，但**不保证**
   在停顿时不误判（可能误切主，随后被 term 规则纠正；会更慢但安全）。

### 6.3 故障检测参数（默认值，可在配置/CLI 覆盖）

| 参数 | 默认 | 作用 | 约束 |
|---|---|---|---|
| `heartbeat_ms` | 50 | leader 心跳周期 | 建议 `election_timeout ≥ 2×heartbeat`（startup 已警告） |
| `election_timeout_ms` | 300 | 选举超时（随机区间上沿 2×，带 `id×47` 偏置） | ≤ 需大于 RTT |
| `lease_duration_ms` | 150 | leader lease 时长 | 与 drift/heartbeat 共同满足 §5.3 |
| `max_clock_drift_ms` | 20 | 允许时钟漂移 | 同上 |
| `Propose` 提交等待 | 10 s（硬编码） | 写 ACK 上界 | 超时返回失败，客户端重试 |
| `Query` 追平等待 | 2 s（硬编码） | 严格读上界 | 超时返回失败，不返回旧值 |
| 归档扫描 | 5000 ms（`ArchiveCoordinatorOptions`） | 旁路归档延迟 | 可配置，夹紧 ≥ 1 ms |
| WAL 段上限 | 1 MiB / 可配条数 | 段轮转 | 与快照回收配合 |

---

## 7. 必须遵守的不变量 I1–I14

> **命名消歧**：本节的不变量写作 `I1…I14`（无连字符）；[`34_...md`](34_崩溃矩阵与恢复语义.md)
> 的崩溃点写作 `P-1`/`F-1`/`S-1`/`I-1`/`A-1`（有连字符）。两者不要混用。
> **既有登记**：本文 I1–I14 与代码里既有的 `R-INV-xx` / `R-SNAP-xx` / `C15-xx` 登记是**覆盖关系**，
> 映射见每条"既有登记"列；既有登记仍然有效，本文只做**契约层的收敛**（哪些必须永远为真）。

### 7.1 安全类（Safety）——违反即可能丢已提交数据

#### I1 Election Safety：每个 term **至多一个** leader

- **陈述**：任意 term 最多一个节点认为自己是 leader 并对外提供写。
- **代码锚点**：任何 term 变更路径必须走统一降级 `StepDownLocked(term, leader_id)`
  （`RaftState::StepDown` + `BecomeFollowerLocked` + lease 失效 + `current_term_committed_=false` +
  `ResetElectionDeadlineLocked` + **hard state fsync 成功后才允许回 `granted=true`/`success`**）。
  覆盖点：`Vote`、`AppendEntries`、`ReplicateOnce` 回包、`Query` 心跳回包、`StartElection`
  （PreVote/正式投票）、快照 `on_higher_term` / `adopt_leader`。
- **测试**：`RaftP0RegressionTest.LeaderStepsDownOnHigherTermRequestVote`、
  `HigherTermVoteOnFollowerKeepsNoLeader`、`SameTermAppendEntriesStepsDownLeaderAndClearsCommit`、
  `HigherTermAppendEntriesStepsDownAndClearsCommit`、`CheckQuorumStepDownClearsTermCommitment`、
  `ElectionTest.LeaderStepsDownWithoutQuorum`。
- **破坏后果**：同 term 双 leader → 可覆盖已提交条目（历史 R-INV-01 的 P0）。
- **既有登记**：R-INV-01 / R-INV-02 / R-INV-04。

#### I2 已提交不丢（Leader Completeness 的系统级表述）

- **陈述**：一旦某条被提交（多数派、当前 term），任何后续 leader 必须包含它；崩溃重启后已提交条目必须可恢复。
- **代码锚点**：`AdvanceCommitIndex` 只提交 `term == current_term` 的条目；`MajorityIndexLocked` 的
  self 进度取 `min(log_.LastIndex(), persisted_index_)`；`StepDownLocked` 落盘失败时**不得**回 success；
  恢复时 `commit_index_ = base_index` + WAL 尾部重放（尾部提交点由 leader 后续 AE 告知）。
- **测试**：`DstTest.CrashedNodeRecoversCommittedEntries`、`DstTest.MutationCommitAnythingIsCaught`、
  `WalCrashTest.KillNineLeavesRecoverablePrefix`、`WalCrashTest.ReplicatedWalRestoresCommittedPrefix`、
  `RaftP0RegressionTest.SingleNodeCommitRequiresFsync`、`WalLogTest.ServerRecoversSegmentedLogAfterRestart`。
- **破坏后果**：已 ACK 数据丢失（直接违反 RPO=0）。
- **既有登记**：R-INV-05（部分已修）/ R-INV-07 / R-INV-09。

#### I3 日志顺序：内存日志下标顺序 == WAL 入队顺序

- **陈述**：同一节点上，`log_.Append` 的先后与 `wal_writer->Append` 的入队先后**必须一致**；
  WAL 记录不含 Raft index，恢复时下标由**物理顺序**决定，顺序错 = 日志分叉。
- **代码锚点**：`log_append_latch_` 把 "`log_.Append` + `wal_writer->Append`" 包成一个顺序临界区
  （`Propose` 与 leader no-op 都走这里）；不能复用 `apply_latch_`（会与 follower `AppendEntries` 互相阻塞）。
- **测试**：`RaftP0RegressionTest.ConcurrentProposeKeepsWalOrderAcrossRestart`、
  `RaftP0RegressionTest.ConcurrentProposeAppliesExactlyOnce`、`DurabilityTest.FollowerWalTruncatesOnConflict`。
- **破坏后果**：重启后同 term 不同 payload 的分叉，冲突检测（只比 term）发现不了 → 静默数据错乱。
- **既有登记**：R-INV-05（P0，已修）。

#### I4 先落盘再回复（term / vote / 日志）

- **陈述**：投票、抬 term、follower ACK 都必须在**对应持久化成功之后**才对外回复；落盘失败一律不回复成功。
- **代码锚点**：`PersistHardStateLocked` 返回 bool，`Vote`/`StepDownLocked`/`AppendEntries` 失败即返回
  `granted=false` / `success=false`；`AppendEntries` 的 WAL `AppendBatch` 失败 → `reply.success=false`；
  WAL 失败同时 `persist_errors_++` 并写 `persist_fail` 事件。
- **测试**：`DurabilityTest.VotePersistsTermAndVoteBeforeReply`、`AppendEntriesTermIsPersisted`、
  `VoteSurvivesKillNine`、`AckSurvivesKillNine`、`FaultInjectionTest.AppendFailureIsNotAcknowledgedAndNotPersisted`。
- **破坏后果**：重启后"忘了投过谁/收过什么" → 同任期双 leader / 已 ACK 丢失。
- **既有登记**：R-INV-02（已修）、C15-3（锁内 fsync 例外 E1）。

#### I5 一任期一票

- **陈述**：`voted_for` 是**按任期**的字段；抬任期必须清票；同 term 不重复投票给不同候选人。
- **代码锚点**：`StepDownLocked` 里 `RaftState::StepDown` 清 `voted_for=-1`；`Vote` 只在
  `voted_for == -1 || voted_for == candidate_id` 时授予；hard state 20 B 格式（`HST1`）含
  `term + voted_for + crc32`，`Load` 校验 CRC。
- **测试**：`RaftStateTest.StepDownClearsVoteAndUpdatesTermAndLeader`、
  `RaftStateTest.StepDownClearsCandidateSelfVote`、`PreVoteTest.FailedPreVoteDoesNotBumpTerm`、
  `ElectionTest.PreVoteDoesNotChangeTerm`。
- **破坏后果**：一个任期两个 leader（见 I1）。
- **既有登记**：R-INV-02 / R-INV-03。

#### I6 Leader Append-Only（leader 不截断自己的已持久日志）

- **陈述**：leader 永不删除/截断自己的日志条目；只有 follower 在冲突检测时截断
  （`Apply` 的 `TruncateFrom` + `RewindTo`）；WAL 写失败时回滚的是**尚未对外生效**的刚 append 条目。
- **代码锚点**：`Propose` 的 WAL 失败分支 `TruncateFrom(reply.index)` + 夹紧 `match/next` 并 `index=0`；
  `AppendEntries` 中 `truncated_at` 与 `RewindTo` 只在 follower 路径。
- **测试**：`RaftP0RegressionTest.ConcurrentProposeKeepsWalOrderAcrossRestart`、
  `FaultInjectionTest.AppendFailureIsNotAcknowledgedAndNotPersisted`、`LogStoreTest` 相关用例。
- **破坏后果**：leader 日志回退 → Leader Completeness 破坏。
- **既有登记**：R-INV-06（已修）。

### 7.2 持久 / 应用类

#### I7 ACK 语义（§3 的契约化）

- **陈述**：`Propose.success=true` ⇒ 多数派持久 + 当前 term 提交 + leader 已 apply（§3.1 W1–W4 全满足）。
- **代码锚点**：`Propose`；`AdvanceCommitLocked`；`ApplyCommitted` 在返回前调用。
- **测试**：`DurabilityTest.AckSurvivesKillNine`、`DstTest.SeededChaosKeepsInvariants`、
  `ClusterFaultsTest.RealClusterHistoryIsLinearizableUnderFaults`（时序敏感，见 §9）。
- **破坏后果**：客户端基于假 ACK 做业务提交 → 丢数据。
- **既有登记**：R-INV-09。

#### I8 WAL 耐久边界（崩溃只允许丢"正在写的那一条"）

- **陈述**：崩溃在 fsync **之前** → 当前记录可丢，但**之前已 fsync 的一条不能少**；
  崩溃在 fsync **之后** → 该记录必须还在。半截记录必须能被恢复逻辑截掉（尾部）或拒绝（中段）。
- **代码锚点**：WAL 记录 = 24 B 头（magic/version/term/lsn/len）+ payload + CRC32；段头 20 B `WLS1`
  （start_index/base_term/CRC）；`CURRENT` manifest；`WalLog::Recover` 截尾；`FaultyWalStorage` 的
  `crash_before_append_at` / `crash_after_append_at`。
- **测试**：`CrashMatrixTest.CrashBeforeFsyncLosesOnlyTheInFlightRecord`、
  `CrashAfterFsyncKeepsTheRecord`、`CrashAtSegmentBoundaryStillRecovers`、
  `WalLogTest.TornTailIsTruncated`、`WalFileTest.TruncatedTailIsDropped`、
  `WalLogTest.CorruptMiddleSegmentIsRejected`。
- **破坏后果**：ACK 变成谎言（丢已确认数据）或恢复时数据错乱。
- **既有登记**：R-INV-09 / C15-6（停机语义）。

#### I9 Apply exactly-once（按 index 顺序，重复 apply 不允许生效两次）

- **陈述**：同一 `(index)` 的日志最多生效一次；`last_applied` 单调；并发 apply 调用者不重复 apply 同一批。
- **代码锚点**：`apply_mutex_` 把"读 target/last_applied → 取 entries → `ApplyBatch` → 写回"包成临界区
  （R-INV-08）；`ApplyBatch` 在 `latch_` 外执行（apply 慢不阻塞选举/心跳）；SQL 状态机另有
  `request_id` 去重缓存作为二道防线。
- **测试**：`RaftP0RegressionTest.ConcurrentProposeAppliesExactlyOnce`、
  `RaftP0RegressionTest.ConcurrentSnapshotMatchesNonIdempotentState`、
  `SqlStateMachineTest.DuplicateApplyIsIdempotent`、`LeaderDuplicateRequestUsesExecutedCache`、
  `DstTest.SeededChaosKeepsInvariants`。
- **破坏后果**：非幂等状态机（计数器 / `UPDATE x=x+1`）双写。
- **既有登记**：R-INV-08（已修）。

### 7.3 读一致性类

#### I10 线性一致读（严格 ReadIndex / lease 快路径）

- **陈述**：`Query.success=true` ⇒ 读发生在"读点 at/after 其调用"的时刻；§5.2 R1–R6 全满足。
- **代码锚点**：`RaftNode::Query`；`QuorumAckedInCurrentTermLocked`（R-INV-11：ack 必须
  `term == 当前 term && success`）；`LeaseConfigSafeLocked`（R-INV-14）。
- **测试**：`MultiNodeTest.ReadIndexRequiresCurrentTermAck`、`ReadIndexRejectsStaleLeaderAfterPartition`、
  `LeaderNoopCommitsBeforeRead`、`LeaseReadFastPathAndPartitionFallback`、`LeaseRejectsUnsafeConfig`、
  `LinearizabilityTest.*`、`ClusterFaultsTest.RealClusterHistoryIsLinearizableUnderFaults`。
- **破坏后果**：读到旧值（违反线性一致承诺）。
- **既有登记**：R-INV-11 / R-INV-12 / R-INV-13 / R-INV-14 / R-INV-15。

#### I11 follower 读的边界（不得冒充线性一致）

- **陈述**：follower 读只能在显式策略下发生；带 `min_apply_index` 时保证"至少看到该读点"；
  否则必须标 `stale=true`；`not_ready` 必须让客户端重试而不是返回不完整结果。
- **代码锚点**：`sql_replica_service.cpp` 的 `follower_policy` 分支（等待 2 s → `not_ready`）；
  `sql_follower_read_total` / `sql_stale_read_total` / `sql_follower_not_ready_total` 指标。
- **测试**：`ReplicaSqlE2ETest.ThreeNodesReplicateSqlAndCatchUpBySnapshot`（内含 follower 读）；
  覆盖不足（§9 G2），C3 补独立用例。
- **破坏后果**：对外承诺"读最新"但实际旧值。
- **既有登记**：新增契约（此前未单独立项）。

### 7.4 快照 / 安装 / 生命周期类

#### I12 快照 = 某下标的完整状态（标号与内容同一时刻）

- **陈述**：`snap-<index>/state.bin` 的内容必须**恰好**是"应用了 ≤ index 日志之后"的状态；
  非幂等状态机恢复后也必须正确。
- **代码锚点**：`SnapshotService::TakeSnapshot` 用 `apply_guard(apply_mutex_)` 把
  "读 last_applied/term → 序列化 → 落盘" 与 `ApplyCommitted` 串行（R-SNAP-10）；
  `SnapshotStore::Save/SaveFromFile` 的 tmp → fsync → rename 原子发布 + MANIFEST（含 `state_crc`/`state_bytes`）。
- **测试**：`RaftP0RegressionTest.ConcurrentSnapshotMatchesNonIdempotentState`、
  `SnapshotStateTest.SaveAndLoadRoundTrip`、`RejectsCorruptState`、`RejectsManifestIndexMismatch`、
  `SnapshotStateTest.AppliesCommittedEntriesAndSnapshotsThenRecovers`。
- **破坏后果**：恢复后状态比日志旧/新 → 静默数据错。
- **既有登记**：R-SNAP-10（已修）。

#### I13 安装快照原子性（restore → publish → install_base）

- **陈述**：安装顺序固定为 ①`restore`（校验状态机接受）→ ②`publish`（落一代快照）→
  ③`install_base`（推进 log/commit/applied + WAL reset，破坏性步骤最后）。任一步失败：
  **不得回 ACK success**、不得留半安装；`restore` 失败不得 publish；`publish` 成功后
  `install_base` 前崩溃 → 重启时 `RecoverFromWal` 可按 store 的 base 自洽修好。
- **代码锚点**：`SnapshotService::InstallChunk` 收尾段（R-SNAP-03/04）；`RaftNode::InstallSnapshot`（v1，全程 `apply_latch_`）；
  `install_base` 回调返回 bool，失败 `persist_errors_++` 且 `reply.success=false`；
  `WalWriter::ResetAtBase`（base 先挪再写）。
- **测试**：`ChunkedSnapshotTest.CorruptChunkIsRejectedWithoutSideEffects`、
  `RestoreFailureDoesNotPublishSnapshotAndSurvivesRestart`、
  `FaultInjectionTest.InstallChunkSaveFailureKeepsLocalLogIntact`、
  `InstallChunkWalResetFailureIsReportedAndSurvivesRestart`、
  `WalLogTest.ResetStartsAtSnapshotBoundary`、`SnapshotTest.InstallSnapshotRestoresFreshFollower`。
- **破坏后果**：follower 被"半个快照"污染 → 丢已 ACK 日志 / 状态错乱。
- **既有登记**：R-SNAP-01 / R-SNAP-03 / R-SNAP-04。

#### I14 生命周期与锁序

- **陈述**：
  1. **单 Raft 锁**：全仓只有一把保护 Raft 状态的锁（`RaftNode::latch_`），不存在"新锁 + 旧锁"并存；
  2. **锁序**：`apply_latch_` / `apply_mutex_` → `latch_` → `StateMachineHost::latch_`；
     快照路径 `take_latch_ → apply_guard(apply_mutex_) → latch_ → StateMachineHost::latch_`；**禁止反向**；
  3. 持 `latch_` 期间**禁止** RPC / WAL fsync / 状态机调用 / 文件 IO；
     **唯一已知例外 E1**：`PersistHardStateLocked` 在锁内 fsync（"先落盘再回 ACK"与 term 同临界区，不能随意移出）；
  4. **生命周期一次性**：`ReplicaApp` 状态机 `kReady → kStarting → kRunning → kStopping → kStopped/kFailed`，
     `Start()` 只能成功一次、`Stop()` 幂等、终态不可再 Start；析构顺序保证 server 线程先停再释放借用依赖；
  5. 停机进入即置 `stopping` 标志：`Propose`/`Query`/`AppendEntries` 入口**快速失败**，不再写 WAL/等 10 s。
- **代码锚点**：`raft_node.h` 顶部线程/锁契约 + 字段注释；`replica_app.h` 生命周期状态机；
  `wal_writer.h` 的 Stop 契约（Submit 与 Stop 竞态收口）；`replica_builder.cpp` 的组件析构顺序。
- **测试**：`S4B01LifecycleRegressionTest.Tlk06ConcurrentStopAndStartRaftNoTerminate`、
  `T11ShutdownWithInflightProposeUnder2s`、`T12LifecycleIdempotentAndRestartRejected`、
  `Tlk01SetMetricsWhileHttpScrapeNoDeadlock`、`ReplicaAppTest.StopIsIdempotentReleasesServerAndBlocksRestart`、
  `DestructorStopsRunningAppWithoutHanging`；CI 的 TSan 54/54 0 races、ASan/UBSan 0。
- **破坏后果**：死锁 / UAF / 停机 hang / 退出路径崩溃。
- **既有登记**：C15-1…C15-10、R-TH-01/02/03/04/07、R-LK-01/02/03/07。

### 7.5 不变量 → 测试 → 门禁 一览

| 不变量 | 主要测试目标 | 静态门禁 |
|---|---|---|
| I1 / I4 / I5 | `raft_p0_regression_test`、`durability_test`、`election_test`、`prevote_test` | `verify_phase6.sh` A2/A3（61 API 未变） |
| I2 / I6 / I8 | `durability_test`、`crash_matrix_test`、`wal_log_test`、`wal_file_test`、`dst_test` | C1（disk 25 文件哈希） |
| I3 / I7 / I9 | `raft_p0_regression_test`、`multi_node_test`、`sql_state_machine_test`、`linearizability_test` | `ci.sh` unit + TSan |
| I10 / I11 | `multi_node_test`、`linearizability_test`、`cluster_faults_test`、`replica_sql_e2e_test` | `ci.sh` unit |
| I12 / I13 | `snapshot_state_test`、`chunked_snapshot_test`、`fault_injection_test`、`snapshot_test` | `ci.sh` unit + C1 |
| I14 | `s4_lifecycle_regression_test`、`replica_app_test`、`replica_embedded_test` | `ci.sh` ASan/TSan/UBSan/Valgrind |

> **缺口**：I11（follower 读）无独立目标；I8 的"真实 torn write"只有 WAL 层测试，**没有**在 Propose/Install
> 窗口真崩溃（见 [doc34](34_崩溃矩阵与恢复语义.md) §6）。C3/C5 补。

---

## 8. SLO 验收、观测与门禁

### 8.1 门禁（当前可直接跑，均只读）

| 门禁 | 命令 | 通过判据 | 现状 |
|---|---|---|---|
| 全量 CI | `bash scripts/linux/ci.sh` | **18 阶段 PASS**；退出码 0 | ✅ C7/C8 实测：**63 target / 548 用例**（C8 9m49s）；方向一前为 [doc31](31_Phase7_P4c_coverage.md) §7：54 target / 438 用例 / 16 阶段 |
| 快速自检 | `bash scripts/linux/ci.sh --quick` | build + unit + layer/docs/format/p6 static + **crash matrix gate** + backup + PITR + stress（10 阶段） | ✅ C8 实测 10/10 PASS |
| 静态不变量门禁 | `bash scripts/linux/verify_phase6.sh --static-only` | S1/S2/S4/S5 + C1（disk 25 文件哈希）+ A2/A3（61 API） | ✅ [doc31](31_Phase7_P4c_coverage.md) §6 |
| 文档检查 | `python3 scripts/lint_docs.py` | 链接/围栏/符号引用 0 错 | ✅ C0 后 72 文件、C8 回填后 **73 文件 PASS** |
| 分层检查 | `bash scripts/linux/check_layers.sh` | `replication` 不反向依赖 `bustub_replica` | ✅ |
| 覆盖率门禁 | `ci.sh` coverage 阶段 | `src/replication` 行 ≥ 83.7% 且新增 8 文件 ≥ 80% | ✅ **85.0% / 90.5%**（C8 复跑行 85.1%） |
| sanitizer | `ci.sh` | ASan 0 error/0 leak；TSan 0 race；UBSan 0；Valgrind 0 | ✅ C7/C8 实测 **63/63 target、0 marker** |

### 8.2 可观测性最小集（SLO 判定必须用）

| 关注点 | 指标/端点 | 语义 | 现状 |
|---|---|---|---|
| 写延迟 | `raft_propose_latency_seconds`（Histogram） | `Propose` 端到端（含 10 s 超时样本） | ✅ |
| WAL 延迟 | `raft_wal_append_seconds`（Histogram） | 组提交等待 + fsync | ✅ |
| 持久化错误 | `raft_persist_errors`（Counter） | WAL/hard state/快照落盘失败累计 | ✅ 关键告警项 |
| 提交/应用进度 | `raft_commit_index`、`raft_last_applied`、`raft_apply_lag`、`raft_log_last_index` | 滞后量 = 应用落后 | ✅ |
| 复制滞后 | `raft_follower_lag_entries`、`raft_peer_match_index`、`raft_peer_next_index`、`raft_peer_last_ack_seconds` | 每 peer 落后/最近通信 | ✅ |
| 选举/角色 | `raft_role`、`raft_term`、`raft_leader_id`、`raft_elections_total`、`raft_leader_changes_total` | 选主抖动 | ✅ |
| 读路径 | `raft_lease_reads_total`、`raft_readindex_fallbacks_total`、`raft_lease_valid` | lease 命中率/回退 | ✅ |
| SQL 读路径 | `sql_follower_read_total`、`sql_stale_read_total`、`sql_follower_not_ready_total`、`sql_leader_read_index_total` | follower 读是否降级 | ✅ |
| 快照 | `raft_snapshots_total`、`raft_snapshot_send_seconds`、`raft_install_snapshots_total`、`raft_install_snapshot_seconds`、`raft_snapshot_bytes` | 快照成本 | ✅ |
| WAL | `wal_fsync_total`、`wal_segments`、`wal_bytes`、`wal_records`、`raft_wal_compactions_total` | 组提交/回收 | ✅ |
| 归档 | `snapshot_archives`、`wal_archives`、`archive_coordinator_started/stopped/retry/failure` | 旁路归档健康 | ✅ |
| 活性 | `GET /healthz` | **恒 200＝进程活着**（不代表能服务） | ✅ |
| 就绪 | `GET /readyz` | Builder/`bustub-replica` 路径：SQL `Fenced()` → 503；`replicationd` 路径：`LeaderId() < 0` → 503 | ⚠️ 两入口语义不同，且只有测试内路由的语义测试（`MetricsTest.HttpEndpointsAndCounters`），见 §9.2 G3 |
| 连接 | `tcp_connections`、`raft_rpc_*` | 网络异常 | ✅ |

> **口径警告**：`/metrics` 的 scrape 会持 registry 锁回调 gauge，gauge 内再取 `latch_`；
> 运行期 `SetMetrics` 曾有 ABBA 风险（R-LK-03，已由 S4 修复并有用例
> `Tlk01SetMetricsWhileHttpScrapeNoDeadlock`）。**不要在 Stop 之后 Render**（借用的指针已被 reset）。

### 8.3 SLO 逐条验证命令（**注意**：C7 计划的 `verify_dir1_slo.sh` 未交付；以下用既有脚本）

```bash
# 1) 写不丢 / 追平（RPO）：3 节点 soak + 随机 kill -9
BUILD_DIR=build-linux SOAK_SECONDS=20 bash scripts/linux/verify_p5.sh 24200
#    判据：所有副本 log >= acked；min(commit) >= acked；RSS <= 512MB；线程 <= 200

# 2) leader 切换（RTO 主体）
BUILD_DIR=build-linux bash scripts/linux/verify_p4.sh 23000
#    判据：kill -9 后能重新选主；输出 "new leader in <ms> after kill -9"（实测 474ms）

# 3) 静态不变量（I1–I14 的代理门禁：API/disk/compile-time 契约）
bash scripts/linux/verify_phase6.sh --static-only

# 4) 崩溃/耐久/一致性测试集
for t in crash_matrix_test durability_test fault_injection_test snapshot_state_test \
         chunked_snapshot_test multi_node_test linearizability_test dst_test \
         raft_p0_regression_test replica_app_test; do
  ./build-linux/test/$t --gtest_brief=1 || exit 1
done

# 5) 全量 CI（含 sanitizer / coverage gate）
bash scripts/linux/ci.sh

# 6) 文档契约检查
python3 scripts/lint_docs.py
```

---

## 9. 不承诺清单与已知缺口（诚实登记）

### 9.1 不承诺（对外材料禁止表述）

1. ❌ **S3/OSS 可用**：默认 `BUSTUB_ENABLE_S3=OFF`；ON 需外部 SDK，aws-sdk-cpp 后端**运行时未验证**
   （[doc29](29_Phase7_P3_S3真实适配.md) §7）。
2. ❌ **自动异地备份 / 秒级 RPO / 任意时间点 PITR**：归档是旁路（默认 5 s 周期）；PITR 只支持
   `--target-index`（WAL v1 无记录时间戳）。
3. ❌ **跨机房/多活强一致**：无 witness、无跨地域配置；分区时只有多数派侧可服务。
4. ❌ **零 flake / Windows 全绿**：`replica_sql_e2e_test` Windows 3 轮 1 绿；
   `cluster_faults_test` 有既有时序 flake（[doc31](31_Phase7_P4c_coverage.md) §9.3）；Windows 无 TSan、无 PITR e2e。
5. ❌ **业务级 SLA**（99.9%、p99 延迟承诺）：本仓没有真实业务压测与容量规划；本文的 SLO 是**可验证的
   契约上限**（10 s / 2 s / ≈700 ms 上界）与**实测点**（474 ms），不是 SLA。
6. ❌ **`/healthz` 200 = 可服务**：它只是进程活着；就绪看 `/readyz`（且两入口语义不同，§8.2）。
7. ❌ **`RunRead` 是集群一致读**：它是本地读（§5.5）。
8. ❌ **对象存储就是备份**：归档成功不等于可恢复；恢复需 Verify/Fetch + PITR 演练。

### 9.2 已知缺口（C1–C8 的输入）

| # | 缺口 | 影响 | 归属阶段 / 最终状态（2026-11-29） |
|---|---|---|---|
| G1 | `ApplyCommitted()` 为 `void`，`ApplyBatch` 失败/异常无可观测返回；异常可能终止线程 | I7/I9 的失败语义不完整 | C2 / C5 → ✅ **已关闭**：`ApplyCommitted` 返回 bool、`apply_errors_` 计数、apply 失败不 ACK（C2）；apply 异常属不可恢复故障的语义边界已注释登记 |
| G2 | follower 读（I11）无独立测试目标；仅在 SQL e2e 内被动覆盖（POSIX、Windows flaky） | SLO-C3 不可回归 | C3 → ✅ 已补 `test/replica/query_read_index_test.cpp`（两步链路/失败路径/三态；`multi_node_test` 既有 ReadIndex 用例保留） |
| G3 | `/readyz` 两个入口语义不同（SQL fence vs leader 存在）；端点语义只有"测试内自建路由"的用例（`MetricsTest.HttpEndpointsAndCounters`），**生产装配无测试**、无统一契约 | SLO-A6 不可依赖 | C7 → ❌ **未关闭**：C7 实际改为崩溃矩阵 + CI 接线；`/readyz` 两入口未统一（见 doc35 §3/§7） |
| G4 | 崩溃矩阵只覆盖 WAL append 前后（`crash_matrix_test`），**Propose/Snapshot/Install/Apply 窗口无真崩测试** | SLO-A4/I8/I12/I13 的窗口语义未验证 | C5 → ✅ **已关闭**：C7 `crash_points_test` 28/28（25 真崩 + 3 等价覆盖，见 doc34 §13） |
| G5 | `snapshot_interval_ms` 默认 0 且只有 `replicationd` 有周期线程；`ReplicaApp` 无自动快照 | RTO 随 WAL 增长（SLO-L4） | C4 / C7 → ❌ **未关闭**：快照周期默认值/自动快照未改；RTO 风险继续登记（doc35 §7） |
| G6 | 无 p50/p99 延迟门槛测试；`raft_propose_latency_seconds` 只有指标无断言 | SLO-L1/L2 不可回归 | C7 → ❌ **未关闭**：无延迟门槛测试、无 SLO 脚本（`verify_dir1_slo.sh` 未交付） |
| G7 | DST（`dst_test`）的 propose 是串行/受控模型，未覆盖"快照安装与 AppendEntries 交错"等真实路径 | I2/I13 的并发窗口 | C6 → ❌ **未关闭**：C6 实际为 SQL RPC 版本协商；DST 交错/`recovery_e2e_test` 未交付 |
| G8 | `cluster_faults_test` / `replica_sql_e2e_test` 的 flake 未隔离 | 门禁可信度 | C7 → ⚠️ **部分**：`ci.sh` 对 doc33 点名的 3 个既有 flake ≤3 次重试隔离；根因为既有锁序/运行时 setter 竞态，未消除 |
| G9 | Windows 无 TSan/PITR e2e；平台差异 35 例 POSIX-only | 平台 SLO 不对等 | C7 / 文档 → ⚠️ **仅登记**：Windows 真崩 0 执行、无 TSan/PITR e2e；C8 Windows 只做 configure/构建面验证 |
| G10 | 归档无运维级 SLO（延迟/落后量/失败率）与告警阈值 | SLO-B2 | C7 → ❌ **未关闭**：归档运维 SLO/告警阈值未做 |
| G11 | ~~**`QueryReply.read_index` 未回填**~~（C3 已修复：成功路径回填、失败路径 -1；wire 不改） | I11/SLO-C3 的"单调读"已成立（有界陈旧，非线性一致） | C3 ✅ 已完成（`QueryReadIndexTest.*`） |

---

## 10. 变更控制（如何修改本契约）

1. **谁能改**：只有方向一的实现阶段（C1–C8）在**同一次提交里**改「实现 + 本文件 + doc34 矩阵 + 对应测试」，
   缺一不可；只改实现不改契约 = 违约。
2. **怎么改**：本文件升 `修订号`（r1→r2…）；I1–I14 的**增删改**必须在 §7 打 `变更标记`；
   SLO 数值变更必须在 §2 表里注明"旧值 → 新值 + 依据"。
3. **回归要求**：每次契约变更必须让 §8.3 的 6 条命令全绿，并且**新增/修改的测试名**写进 doc34 对应崩溃点。
4. **禁止**：把"未覆盖的窗口"从 doc34 删除来让门禁变绿；把 flake 用例从 TARGETS 移除而不登记（参考
   [doc31](31_Phase7_P4c_coverage.md) §6 的 rebaseline 做法：留旧值 + 理由 + 逐行 diff）。

---

## 11. 与其它文档的关系

| 文档 | 关系 |
|---|---|
| [`28_Phase6完成报告.md`](28_Phase6完成报告.md) | Phase 6 终态数字来源（50 target/353 用例/16 阶段/覆盖率 81.2%）；**其"未交付 C++ PITR 工具"已被 Phase 7 覆盖**，当前以 `tools/bustub-pitr` 为准 |
| [`29_Phase7_P3_S3真实适配.md`](29_Phase7_P3_S3真实适配.md) | S3 边界（OFF/ON、FATAL_ERROR、未验证项）——本文 §9.1-1 的直接依据 |
| [`30_Phase7_P4b_legacy退场与测试装配迁移.md`](30_Phase7_P4b_legacy退场与测试装配迁移.md) | `ReplicatedWal` 退场/测试装配迁移；生产链接图 0 legacy 符号 |
| [`31_Phase7_P4c_coverage.md`](31_Phase7_P4c_coverage.md) | 54 target/438 用例/覆盖率门禁/门禁 rebaseline 口径 |
| [`32_...md`（本文）](32_系统SLO与一致性契约.md) | 契约层：SLO + I1–I14 + 读一致性 + 故障模型 |
| [`33_方向一正确性硬化方案.md`](33_方向一正确性硬化方案.md) | 执行层：W1–W7 / C0–C8 / 文件级改动 / 验收 / 风险 |
| [`34_崩溃矩阵与恢复语义.md`](34_崩溃矩阵与恢复语义.md) | 验证层：P/F/S/I/A 崩溃点 × 期望恢复状态 × 测试名 |
| [`13_RaftNode风险审查.md`](13_RaftNode风险审查.md) | 历史风险登记（R-INV/R-SNAP/R-LK/R-TH）；本文 I1–I14 的"既有登记"列引用它 |
| [`15_Raft锁序与线程契约.md`](15_Raft锁序与线程契约.md) | C15-1…C15-10 锁序/线程契约；本文 I14 的原始出处 |
| [`artifacts/rollback/dir1_c0_20261128/MANIFEST.md`](../../artifacts/rollback/dir1_c0_20261128/MANIFEST.md) | C0 只读基线（66 文件；校验 66/66、dry-run 66/66） |
