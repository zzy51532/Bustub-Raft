# 分布式系统与 Raft 复制层

> 整合文档 03｜目标读者：已经能跑 BusTub、准备讲复制层/面试/继续改代码的人。
>
> 本文把仓库里分散的分布式系统、Raft、复制层资料收拢成一条线：
> **Raft 基础 → 复制层 P0–P5 → 当前 SQL 复制 MVP → 快照/ReadIndex/lease/认证/备份 → 事务/物理 checkpoint/WAL 记录级缺口 → 论文路线 → 深水题 → 4 周路线。**
>
> 证据基线：`replication 0.4.0`、线协议能力 v4、SQL 复制 MVP 第二版（2026-11-25）。
>
> **2026-12-11 实现更新**：SQL 状态机的 `request_id` 去重已改为 per-client 有界窗口（`max_seq / watermark / recent`，窗口 4096），快照升到 **SQP6**；下文凡出现 `executed_requests_ / results_` 的段落是旧实现描述，以本节 §3.8 与当前代码为准。
> 所有机制都尽量落到**当前的函数/文件**；行号会漂移，正文以函数名为锚点。

## 0. 先读这一页

### 0.1 状态标记（全文统一）

| 标记 | 含义 | 判断标准 |
|---|---|---|
| ✅ **已实现** | 代码在仓库里、有测试/演练覆盖，可以现场指出函数 | 能指出入口函数 + 至少一个测试/脚本 |
| 🟨 **部分实现** | 主路径可用，但边界/规模/自动恢复不完整 | 能说清“哪一半有、哪一半没有” |
| 📐 **方案** | 只有设计/接口/文档，没有可运行实现 | 只能讲“打算怎么做”，不能讲“我做了” |
| ⛔ **不能声称** | 现有证据不支持这句话，或被实现细节反驳 | 主动承认，给出替代说法 |

### 0.2 数字口径（每个数字都要带测量条件）

| 数字 | 含义与条件 |
|---|---|
| **58 target / 559 例** | 默认 gtest：553 PASS + 6 SKIP（原 552 + 新增 7 个 linearizability 用例）；legacy 8 target / 35 例由独立 job 覆盖 |
| **84.7% 行** | 覆盖率只统计 `src/replication`（7890/9317 行，门禁 ≥83.7%）；`src/bustub_replica` 不计入 |
| **TSan 0 races** | 全量 CI 的 TSan 构建在当前 58 target 内未报竞争；不等于“无线程 bug” |
| **网络混沌** | KV+proxy 7 场景 × 3 seeds = 21/21；netns/tc netem 4/4（root）；SQL 4/4（dedup `COUNT(*)=100`） |
| **P5 soak 20 s** | 3 节点持续写、13 次 kill -9：ACK **244**，三副本 `log=commit=244` |
| **showcase** | 3 节点 D7 剧本 ACK 40/40（404 ms）、kill leader 706 ms、追平 201.5 ms；另有 5 节点报告 60/60、596 ms、124 ms，场景不同不要混用 |
| **N=5 集群 3 项** | `multi_node_test` 真实 socket：选举+复制 20 条、挂 2 follower 仍可写、挂 3 个失 quorum 写失败 |
| **SQL 复制 28 个单测** | `SqlCommandTest` 5 个 + `SqlStateMachineTest` 16 个（含事务/fence/no-op/快照去重/重启保持 fence/快照恢复不清 fence 等） |
| **SQL 快照实测** | 单节点 `snapshot index=6`；三节点物理快照 `index=5 bytes≈139k`，清空 follower 后自动安装并查回数据 |

> 历史口径（143/143、79.0%、552 例、124 用例 / 83.5% / 951 ms 追平 / 862 ms 选主）是改造前数字，不要在面试中当“当前值”用。当前网络混沌口径见 [混沌测试与线性一致性](../混沌测试与线性一致性.md)。

### 0.3 三句话概括这个项目

1. **复制层**：在 BusTub 的 WAL 之上补了一套可部署的 Raft——`ReplicaServer` 负责角色/日志/提交/快照，
   `WalWriter` 负责组提交，`WalLog` 负责分段 WAL，`SnapshotStore` 负责状态机快照。
2. **SQL 层**：`bustub-replica` 把 SQL 包成**命令**放进 Raft；leader 提交后执行、follower 按同一顺序执行，
   用 `request_id` 去重、`FENCE` 防静默分歧、Step 3 物理快照（catalog + DB 文件 + 索引重建）。
3. **边界**：这不是生产级分布式 SQL。没有成员变更、mTLS、PITR；SQL 复制是**命令级**而不是 WAL 记录级；
   事务跨切主有 promotion abort 基础，但完整 session/恢复、WAL 记录级仍是方案；物理快照已落地。

### 0.4 目录

- [1. Raft 基础与代码映射](#1-raft-基础与代码映射)
- [2. 复制层 P0–P5](#2-复制层-p0p5)
- [3. 当前 SQL 复制 MVP](#3-当前-sql-复制-mvp)
- [4. 快照、ReadIndex、lease、认证、备份](#4-快照readindexlease认证备份)
- [5. 事务 / 物理 checkpoint / WAL 记录级缺口](#5-事务--物理-checkpoint--wal-记录级缺口)
- [6. 论文阅读路线：5 篇新论文与项目映射](#6-论文阅读路线5-篇新论文与项目映射)
- [7. 深水题：36 问（含追问与危险答案）](#7-深水题36-问含追问与危险答案)
- [8. 4 周学习/实验路线 + 自测清单](#8-4-周学习实验路线--自测清单)
- [附录 A：代码地图](#附录-a代码地图)
- [附录 B：证据命令与资料索引](#附录-b证据命令与资料索引)
- [附录 C：一页速查](#附录-c一页速查)

---

## 1. Raft 基础与代码映射

> 读完这一节，应该能不看文档画出三条链：**选举链、写链、读链**，并说出每条链上“哪一步失败会怎样”。

### 1.1 分层与文件地图

| 层 | 文件 | 职责 | 不负责 |
|---|---|---|---|
| 上层接入 | `src/include/recovery/log_manager.h`、`log_manager.cpp` | 产生 `LogRecord`；`AttachReplicatedWal` 是进程内 harness 接线点 | 不懂副本、不选主 |
| 复制核心 | `src/include/replication/tcp_transport.h`、`src/replication/tcp_transport.cpp` | `ReplicaServer` 的角色/日志/提交/RPC/快照调度 + `TcpTransport` 客户端 | 不直接写文件 |
| 落盘接口 | `src/include/replication/wal_storage.h` | 抽象单文件/分段 WAL | 不做组提交 |
| 落盘实现 | `wal_file.*`、`wal_log.*`、`hard_state.*`、`snapshot_file.*`、`snapshot_store.*` | 记录格式、CRC、fsync、目录布局、原子发布 | 不懂 Raft |
| 组提交 | `wal_writer.*` | 合并并发 append 成一次 write+fsync | 不做日志匹配 |
| 状态机 | `src/include/replication/state_machine.h` | `Apply/Serialize/Restore/Reset/Query` | 不碰日志/文件 |
| 可观测 | `metrics.*`、`http_server.*`、`log.*`、`startup.*`、`config.*` | 指标、探针、JSON 日志、启动校验 | 不参与复制 |
| SQL 复制 | `src/include/bustub_replica/sql_command.h`、`sql_state_machine.h`、`src/bustub_replica/*` | 命令 envelope、SQL 状态机、fence、逻辑 dump | 不做 WAL 记录级复制 |
| 进程/工具 | `tools/replicationd`、`tools/bustub-replica`、`tools/raftctl`、`tools/bustub-sql-client` | 每副本进程、运维客户端、演示 | 不实现协议 |
| 测试/演练 | `test/recovery/*`、`test/replica/*`、`scripts/linux/*` | 单测、故障注入、soak、P4/P5 演练 | 不改产品逻辑 |

详细逐文件导读见 [代码文件导读-功能串联.md](../代码文件导读-功能串联.md)，逐操作时序图见 [时序图-Raft操作代码级.md](../时序图-Raft操作代码级.md)。

### 1.2 一条日志条目的生命周期（先建立总图）

```text
客户端/raftctl
  │  kPropose(payload, lsn)
  ▼
ReplicaServer::Propose                     ← 只有 LEADER 接受
  │  锁内：term 检查、log_.Append、reply.index
  │  锁外：WalWriter::Append（组提交，fsync 成功才继续）
  │  锁内：persisted_index_ 推进
  │  循环最多 10 s：ReplicateOnce() → 多数派
  ▼
ReplicateOnce
  │  FillAppendEntries 组包（单窗 ≤4096 条 / 8 MiB 预算）
  │  TcpTransport::SendAppendEntries → kAppendEntries
  ▼
follower ReplicaServer::Apply
  │  apply_latch_ 串行 → term / prev 检查 → 冲突截断 → 锁外落盘
  │  commit = min(leader_commit, last_index) → ApplyCommitted
  └─ 回 kAppendReply(success, match, x_term/x_index/x_len)
  ▼
leader 锁内：match/next 更新 → AdvanceCommitLocked
  │  取 match 中位数，只提交 TermAt(index)==current_term 的条目
  ▼
ApplyCommitted → StateMachine::Apply → ProposeReply(success,index)
```

四个容易混淆的下标：

| 名字 | 含义 | 是否持久化 |
|---|---|---|
| `commit_index` | 已被多数派确认的最大 index | 否；重启从快照 base 重新推进 |
| `last_applied` | 已交给状态机的最大 index | 否；由快照 + 重放恢复 |
| `persisted_index` | 本地 WAL 已 fsync 的最大 index | 间接（WAL 本身） |
| `wal base_index` / `snapshot_index` | 前缀已进快照、恢复时跳过的边界 | 是（manifest / MANIFEST） |

约束：`wal_base ≤ snapshot_index`（否则拒绝启动）、`last_applied ≤ commit_index`。

### 1.3 角色、任期与 hard state

- 角色枚举在 `src/include/replication/raft_types.h`（`Role`/`RoleName`）；生产路径不再依赖测试 harness 的 `replicated_wal.h`。
- `ReplicaServer` 的核心字段（都在 `latch_` 下）：`current_term_`、`voted_for_`、`role_`、`leader_id_`、
  `log_`、`commit_index_`、`last_applied_`、`persisted_index_`、`next_index_[]`、`match_index_[]`、`last_ack_[]`；
  读相关还有 `current_term_committed_`、`lease_term_`、`lease_expiry_`。
- **hard state**：`hard_state.h/.cpp` 的 20 字节记录（magic + version + term + voted_for + CRC32），
  写路径 `tmp → fsync → rename → 目录 fsync`；入口 `HardState::Save`、`ReplicaServer::LoadHardState`、`PersistHardStateLocked`。
- **顺序规则**：抬任期/投票必须先 `PersistHardStateLocked()` 成功，再改回复内容。`Vote` 里如果落盘失败，
  要回滚 `voted_for_` 并拒绝，不能出现“投了但没记住”。

> 为什么这么较真：同一任期投两票 → 两个 leader → 日志分叉。Raft Figure 2 的持久化要求不是建议，是安全性前提。

### 1.4 选举：两阶段 PreVote → 正式投票

入口：`RaftLoop`（每 10 ms 醒一次）→ `StartElection` → 各 peer 的 `Vote` → 回包计票。

```text
RaftLoop: 非 leader 且 now >= election_deadline_
  → StartElection
      阶段 1（PreVote）：
        prevote_term = current_term_ + 1（只是“想抬到”的任期）
        request.pre_vote = true，不抬任期、不落盘、不记票
        对端 Vote 的 pre_vote 分支：只按日志新旧回答 granted
        预投票 < quorum → 退位、重置超时、term 不变（核心收益）
        对端 term >= prevote_term → 对齐到更高 term 后退出，不硬选
      阶段 2（正式选举）：
        role_=CANDIDATE、++current_term_、voted_for_=self
        PersistHardStateLocked() 成功才发 RequestVote(pre_vote=false)
        对端正式分支：term 比较 → 日志新旧 → voted_for_ 冲突 → 先落盘再 granted
        votes >= n/2+1 → role_=LEADER、初始化 next/match/last_ack
        ReplicateOnce() 发首轮心跳
```

关键代码与回归：

| 行为 | 代码锚点 | 测试/证据 |
|---|---|---|
| 预投票失败不抬 term | `StartElection` 的 PreVote 分支 | `prevote_test.FailedPreVoteDoesNotBumpTerm` |
| 预投票先于正式投票 | 同上 + `Vote` | `prevote_test.PreVoteRoundPrecedesRealVote`（假 peer 抓包断言顺序） |
| 随机超时防分裂 | `ResetElectionDeadlineLocked`（`election_timeout + id*47` 起，再取均匀随机） | `election_test`、`symmetric_raft_test` |
| 落盘后才投票 | `Vote` + `PersistHardStateLocked` | `durability_test.VotePersistsTermAndVoteBeforeReply` |
| 新 leader 的 no-op | `StartElection` 当选分支 append 空 payload 条目 | `MultiNodeTest.LeaderNoopCommitsBeforeRead` |

**当选后为什么立刻写一条空条目（leader no-op）**：

- 新 leader 的 `commit_index_` 可能还停在旧任期位置；直接拿它当读点，可能读不到上一任期“已提交但尚未在新 leader 的 commit 里体现”的条目；
- 写一条当前任期空条目并复制提交，`AdvanceCommitLocked` 会置 `current_term_committed_ = true`，读路径才允许回答
  （`Query` 在 `current_term_committed_ == false` 时直接失败）；
- 这是 Raft §8 的工程化做法，不是“多发一条日志”。

### 1.5 复制：Propose / ReplicateOnce / Apply / 提交

**leader 侧 `Propose`**（`ReplicaServer::Propose`）：

1. 锁内检查 `role_ == LEADER`；不是就 `append_rejects_total_++` 并带回 `leader_id`；
2. `log_.Append(entry)`，`reply.index = log_.LastIndex()`；
3. 锁外 `wal_writer_->Append(entry)` —— 组提交 + fsync；失败 `persist_errors_++`、`success=false`，**绝不回成功**；
4. 锁内推进 `persisted_index_`；
5. 10 s 循环：每 1 ms 检查 `commit_index_ >= reply.index`，期间调 `ReplicateOnce()`；
6. 已提交 → `ApplyCommitted()`（返回前把状态机推到该下标）→ `success=true`；
7. 超时/失去 leader → `success=false` + 当前 `term/leader_id`，让客户端重试。

**follower 侧 `Apply`**（`ReplicaServer::Apply`）：

1. `apply_latch_` 串行整条 AppendEntries；
2. 锁内：term 检查；term 更高 → 先 `PersistHardStateLocked()`；认领 `leader_id_`；重置选举计时；
3. `prev_log_index > LastIndex()` → 回 `x_len = LastIndex()+1`；
4. `prev_log_index >= BaseIndex && TermAt(prev) != prev_term` → 回 `x_term/x_index`（快速回退）；
5. 逐条：`index <= BaseIndex` 跳过；同 index 不同 term → `TruncateFrom(index)` + 追加；否则追加；
6. 锁外：有冲突先 `RewindTo(truncated_at - 1)`，再 `AppendBatch(to_persist)`；
7. 失败 → `persist_errors_++`、`reply.success=false`；
8. 锁内：`persisted_index_ = LastIndex()`、`commit = min(leader_commit, LastIndex())`、`reply.success=true`；
9. 锁外 `ApplyCommitted()`（**ACK 之前状态已推进**）。

**leader 处理回复 `ReplicateOnce`** 的三种快速回退：

| follower 回复 | leader 动作 |
|---|---|
| `success=true` | `match = max(match, reply.match)`；`next = match + 1` |
| `x_len>0 && x_term==0` | follower 日志太短：`next = max(1, x_len)` |
| `x_term != 0` | 从 `LastIndex` 往回找该 term 的最后一条：`next = 该条+1`；找不到用 `x_index` |
| 其他失败 | `next = max(1, next-1)`（逐条回退，兜底） |

**提交规则 `AdvanceCommitLocked`**：

```text
MajorityIndexLocked: 把 (自己 LastIndex, 各 peer match) 从大到小排序，取 n/2 位置
candidate = majority index
for index = candidate down to commit+1:
    if commit_anything_ || TermAt(index) == current_term_: commit = index; break
```

生产实现没有 `commit_anything_`（那是 DST 的突变开关）。**只提交当前任期**，旧任期条目靠当前任期的新条目顺带推进。

### 1.6 五条安全性规则 → 代码落点

| Raft 规则 | 在本项目里的落点 | 破坏它会发生什么 |
|---|---|---|
| 选举安全：一个 term 最多一个 leader | `Vote` 的 `voted_for_` + hard state 持久化 | 同任期双主、日志分叉 |
| Leader 只追加 | `Propose` 只 `Append`；冲突截断只发生在 follower `Apply` | leader 覆盖历史 |
| 日志匹配：同 index+term ⇒ 前缀相同 | `Apply` 的 `prev_index/prev_term` 检查 + `TruncateFrom` | 提交内容不一致 |
| Leader 完整性：已提交条目出现在所有更高 term leader | 只提交当前任期 + 选举限制（日志新旧） | 已提交条目被覆盖 |
| 状态机安全：同 index 只 Apply 一次、顺序一致 | `last_applied` 单调、单线程 `ApplyCommitted`、快照 base | 状态机回退/重复执行 |

### 1.7 线程模型、锁与“失败”的三种语义

**线程**：

| 线程 | 职责 |
|---|---|
| accept + 每连接 worker | 收发帧，调用 `Apply/Vote/Propose/Query/InstallSnapshotChunk` |
| `RaftLoop`（10 ms） | 选举检查、心跳、`ReplicateOnce` |
| `WalWriter` IO 线程 | 组提交，真正 write+fsync |
| daemon 快照线程 | 周期 `TakeSnapshot()` |
| HTTP 线程 | `/metrics` `/healthz` `/readyz` |

**锁层次（从外到内）**：`apply_latch_` → `state_machine_latch_` → `latch_`（叶子锁）。
`WalWriter::io_mutex_` 串行真正写文件；`snapshot_send_latch_` 保护发送进度；`snapshot_stage_latch_` 保护安装暂存。
规矩只有两条：**持 `latch_` 时绝不 fsync、绝不发网络 RPC**。

**三种失败别混**：

1. **RPC 失败**：等同丢包，下一轮重试；
2. **持久化失败**：`persist_errors_++`，绝不回 success；
3. **没有多数派**：Propose 失败并带 `leader_id` 提示；Query 直接失败（宁可不可读，也不返回可能过期的值）。

### 1.8 线协议：帧、消息类型与一个已知不一致

```text
frame := magic(4) | version(1) | type(1) | reserved(2) | body_len(4) | body
         所有整数小端；body 格式由 type 决定
```

常用常量（`tcp_transport.cpp` 顶部）：`kMagic=0x314C5242`、帧头 12 B、`kMaxBodyBytes=8 MiB`、
`kMaxEntriesPerRequest=4096`、`kMaxPayloadBytes=1 MiB`、`kMaxSnapshotChunkBytes=64 KiB`、
服务端连接超时 3 s、RPC 超时 200/500 ms。

消息类型（节选）：

| 值 | 类型 | 方向 |
|---|---|---|
| 1/3 | `kAppendEntries` / `kAppendReply` | leader ↔ follower |
| 6/7 | `kRequestVote` / `kRequestVoteReply` | candidate ↔ peer |
| 10/11 | `kPropose` / `kProposeReply` | client → leader |
| 12/13 | `kInstallSnapshotChunk` / `kInstallSnapshotChunkReply` | leader → follower |
| 14/15 | `kQuery` / `kQueryReply` | client → leader |
| 18 | `kAuth` | 连接第一帧（开启认证时） |
| 19/20 | `kTakeSnapshot` / `kTakeSnapshotReply` | raftctl → 节点（在线备份） |

**已知不一致（必须知道）**：`version.h` 里的 `kProtocolVersion = 4` 是**能力版本**（含分块快照/Query/SQL RPC），
而帧头里的 version 常量仍是 **3**（线格式）。这是刻意保持的：12–15、18–20 是追加消息，旧节点遇到未知 type 直接关连接，
不会误解码；改帧头版本会让旧节点在握手阶段拒掉所有连接，滚动升级更麻烦。排障时别把两个“版本号”当成一个。

### 1.9 与 BusTub `LogManager` 的边界（最容易被讲错）

```text
BusTub SQL 写 → LogManager::AppendLogRecord
                 ├─ 未 attach：本地 WAL
                 └─ attach ReplicatedWal（进程内 harness）：
                      ReplicatedWal::Append → 进程内多数派 → 返回 LSN

网络复制 replicationd → ReplicaServer + TcpTransport + KV/LogPrefix 状态机（不经过 SQL 引擎）
SQL 复制 bustub-replica → ReplicaServer + SqlCommandStateMachine（命令级，不经过 WAL 记录）
```

所以准确说法是：**“复制层接在 WAL/LogManager 这一层；网络实现是独立复制进程；SQL 复制 MVP 是另一条命令级链路。”**
不能说“BusTub 的 SQL 查询会自动复制到 3 个节点”。详见 [全项目代码阅读顺序-BusTub核心+复制层.md](../全项目代码阅读顺序-BusTub核心+复制层.md) §9.2。

---

## 2. 复制层 P0–P5

> P0–P5 不是六个功能，而是**一条“先正确、再可看、再可控、再可部署、最后可证明”的工程顺序**。
> 每一阶段都对应一组函数与一组测试；讲项目时按“目标 → 机制 → 代码 → 测试 → 边界”展开。

### 2.1 阶段总览

| 阶段 | 一句话目标 | 主要交付 | 状态 |
|---|---|---|---|
| P0 | 不丢数据 | 每副本落盘、fsync-before-ACK、hard state、组提交、PreVote/CheckQuorum、v1 快照、客户端去重（harness 路径） | ✅ |
| P1 | 可观测、可配置 | `MetricsRegistry` + `/metrics` `/healthz` `/readyz`、`--config`、结构化日志 | ✅ |
| P2 | 磁盘不随写入线性增长 | 分段 WAL（`wal-<start>.log` + `CURRENT`）、懒切段、整段回收、段内截断 | ✅ |
| P3 | 真快照 + 落后副本追平 | `StateMachine` 抽象、`SnapshotStore` v2 世代目录、分块 `InstallSnapshot` | ✅ |
| P4 | 能部署、能运维 | `--check-config`、SIGTERM 优雅停机、JSON 日志、`--bind`/跨机 peers、systemd/K8s、`raftctl` | ✅ |
| P5 | 证明它对 | 故障注入、崩溃矩阵、soak、网络故障 + 线性一致性、DST（含突变校准） | ✅ |

### 2.2 P0：不丢数据的“五个顺序”

P0 的核心不是“实现了 Raft”，而是把五条顺序钉死。面试时最好先讲这五条，再展开模块。

| # | 顺序 | 代码落点 | 被什么测试钉住 |
|---|---|---|---|
| 1 | **日志先于 ACK**：follower 先 fsync 再回 `success=true` | `ReplicaServer::Apply` → `WalWriter::AppendBatch` | `durability_test.FollowerPersistsBeforeAck` |
| 2 | **投票先于回复**：term/voted_for fsync 成功才 `granted` | `Vote` → `PersistHardStateLocked` → `HardState::Save` | `VotePersistsTermAndVoteBeforeReply` |
| 3 | **日志先于状态机**：先落盘/提交，再 `ApplyCommitted` | `Apply` 第 8–9 步、`Propose` 提交后 | 崩溃矩阵 + `log_replication_test` |
| 4 | **快照先于 GC**：先 `SnapshotStore::Save`，再 `CompactWal` | `TakeSnapshot` | `snapshot_state_test`、`fault_injection_test` |
| 5 | **冲突先截断再追加**：内存与磁盘都回退 | `log_.TruncateFrom` + `wal_writer_->RewindTo(truncated_at-1)` | `durability_test.FollowerWalTruncatesOnConflict` |

#### 2.2.1 WAL 记录格式与恢复

单条记录（`WalFile` / `WalLog` 共用 `wal_record.h` 的编码）：

```text
magic 'WAL1'(4) | version(1) | reserved(3) | term(4) | lsn(8) | len(4) | payload(len) | crc32(4)
```

- 24 B 头，全小端；CRC 覆盖 header + payload；
- CRC 不是防篡改，是回答“这条是不是只写了一半”：恢复遇到第一条 CRC 不匹配就截断到它之前；
- `Recover` 的四个截断点：头短读 / magic 或 version 错 / `len` 超上限 / payload 短读或 CRC 错；
- **只有最后一段允许截断**；中间段损坏 → 拒绝启动（不能悄悄丢一段）。

#### 2.2.2 组提交 `WalWriter`

- 专用 IO 线程 + 队列 + **0.5 ms 合并窗口**：窗口内任务合并成一次 write + 一次 fsync；
- `Task` 支持普通 append、`rewind`、`reset`、`truncate`；含截断的批次不能合并，按入队顺序串行执行；
- `Stop()` 会排空队列再退出，所以“已 ACK 的写入一定已 fsync”；
- 实测：`WalFile` 路径 8 线程并发 200 次 append → **25 次 fsync**（逐条是 200 次），
  由 `WalFileTest.GroupCommitBatchesFsyncs` 固化；
- 默认分段路径 `WalLog::AppendBatch` 已改为整批 buffer：段内一次 `fwrite+fflush+fsync`，跨段每段一次；
  组提交收益在分段路径生效（2026-12-11）。

#### 2.2.3 心跳、随机超时、PreVote、CheckQuorum

- 心跳 50 ms；选举超时 300 ms 起，每个节点再加 `id*47` 偏移，避免同票分裂；
- PreVote 不抬任期、不落盘、不记票，只回答“如果你真来拉票，我会不会投你”；
- CheckQuorum：leader 在 `3 × election_timeout` 宽限期后检查最近 ACK，不够多数派就主动退位；
- `last_ack_` 在 `reply.success=false` 时也会更新（只要 transport 成功）——这表示“对端仍接受我的 term”，对存活判断合理，
  但**不能**当成严格 ReadIndex 的读时刻确认（见 §4.3）。

#### 2.2.4 v1 快照与客户端去重（两个历史边界）

- v1 快照（`SnapshotFile`）的内容是“1..last_index 的日志前缀”：能追平、能省内存，但**体积等于日志前缀**，这是 P3 要解决的问题；
- 去重 `(client_id, seq) → index` 在 `ReplicatedWal::AppendInternal`（进程内 harness）里，**不在每进程 daemon 的 `ReplicaServer::Propose` 路径**；
  去重表只在内存、重启清空。SQL 复制 MVP 的去重是另一套（per-client `request_id` 窗口 + 快照 SQP6），见 §3.8。

### 2.3 P1：没有指标就没有验收

- `MetricsRegistry`：Counter / Gauge / Histogram + Prometheus 文本渲染；Gauge 存 `std::function<double()>`，渲染时现算；
- `HttpServer`：最小 HTTP/1.1，`/metrics`、`/healthz`、`/readyz`；`/readyz` 的实现是“有 leader 才 200”；
- `ReplicaConfig`：key=value，未知 key 直接失败（防止拼写错误静默生效）；
- 关键指标：`raft_role/term/leader_id`、`raft_log_last_index/commit_index/last_applied`、`raft_peer_match_index`、
  `wal_fsync_total`、`wal_bytes/segments/records`、`raft_snapshot_index/bytes`、`raft_persist_errors`、RPC 延迟直方图。
- **为什么 P1 在 P2 之前**：没有 `raft_commit_index` 和 `wal_fsync_total`，后面分段 WAL/快照的回归只能靠 printf 猜。
  指标口径见 [指标说明.md](../指标说明.md)。

### 2.4 P2：分段 WAL 与整段回收

#### 2.4.1 磁盘格式

```text
<data-dir>/CURRENT                 # 文本：version / base_index / segment 列表
<data-dir>/wal-<start_index>.log   # 段头 20B：magic 'WLS1' | version | start_index | base_term | CRC
                                   # 记录：与单文件完全相同的 24B 头 + payload + CRC
```

- 段名 `wal-<start_index>.log`（9 位零填充）自带起始下标，恢复时按文件名排序 + 段内顺序就是 index，不需要索引表；
- `CURRENT` 只持久化 `base_index` 和排障用的段列表；**恢复以目录扫描为准**，manifest 写一半崩了也不丢日志。

#### 2.4.2 懒切段、恢复与回收

| 操作 | 行为 | 关键点 |
|---|---|---|
| 追加 | 写之前判断当前段满没满（默认 64 MiB / 100 万条），满了先 `Rotate` | 不会留下“空的下一个段”，文件数可对账 |
| 恢复 | 扫描目录 → 逐段校验 → 只读 `snapshot_index` 之后的段 | 最后一段允许截断半条；中间段坏拒启 |
| 回收 | `TruncateBefore(index)` 删“整段 end ≤ index”的旧段 | 活动段永远保留；GC 是 `unlink`，不重写 |
| 重置 | `Reset` 清空段，从 `base+1` 重新开始 | 装快照/迁移用 |
| 回退 | `RewindTo(records)` 只截目标段到记录边界 + 删后续段 | 前面的段一个字节都不动 |

恢复安全的两条硬规则：

1. `snapshot_index < WAL base` → 拒绝启动：中段日志已经没了，装出来的状态一定是错的；
2. 只有最后一段允许截断；中间段 CRC/段头坏 → 拒绝启动。

#### 2.4.3 顺带修掉的真 bug：`FlushCommitted` 重复写盘

`ReplicatedWal::FlushCommitted()` 会被 Append 主路径和复制 worker 并发调用，两者都在锁外计算“已提交未落盘”区间，
导致同一批记录被写两遍。表现是 `compaction_test` 偶发“WAL 里剩 2 条而不是 1 条”，曾被误判为 Windows 抖动。
修法：`wal_flush_mutex_` 把“算区间 → 写盘 → 推进 `persisted_index_`”整体串行。
这个故事很适合面试：**并发 bug 的表象是“偶发数据多了一条”，根因是两个线程对同一区间的无锁计算。**

### 2.5 P3：状态机快照与分块安装

#### 2.5.1 状态机抽象

```cpp
class StateMachine {
  virtual void Apply(const WalEntry &) = 0;
  virtual bool Serialize(std::vector<char> *) = 0;
  virtual bool Restore(const char *, size_t) = 0;
  virtual void Reset() = 0;
  virtual bool Query(const std::string &key, std::string *value);  // 默认 false
};
```

三类实现（前两个是复制层内建，第三个在 SQL 复制层）：

| 实现 | 状态 | 序列化格式 | 用途 |
|---|---|---|---|
| `LogPrefixStateMachine` | 日志前缀 | `count + {term,lsn,len,payload}` | 兼容 v1、测试 |
| `KvStateMachine` | KV map | `count + {klen,key,vlen,value}`（按 key 升序） | 演示/测试 |
| `SqlCommandStateMachine` | BusTub 整库 + 请求去重表 | 物理快照 `SQP3`（SQLS v2 fallback） | SQL 复制 MVP |

`KvStateMachine` 的压缩比是 P3 的“眼见为实”：测试里 1000 条日志只对应 3 个 key，序列化后 < 200 字节——快照不再等于日志。

#### 2.5.2 v2 快照存储

```text
<snapshot-dir>/snap-<last_index>/MANIFEST    # version/last_index/last_term/state_bytes/state_crc
<snapshot-dir>/snap-<last_index>/state.bin
```

写入（`SnapshotStore::Save`）：

```text
mkdir snap-N.tmp → 写 state.bin + fsync → 写 MANIFEST + fsync
→ fsync(tmp 目录) → rename(tmp, snap-N) → fsync(父目录)
→ CleanupOlderThan(Scan())（默认保留最近 2 代）
```

加载（`SnapshotStore::Load` / `ReadGeneration`）：只认最新一代，逐项校验目录名与 `last_index`、
`state_bytes` 与实际文件长度、`Crc32(state)`；**最新一代坏了就报错，不退回旧代**——避免“悄悄回到更旧状态”。

#### 2.5.3 `TakeSnapshot` 的顺序

```text
state_machine_latch_ 与 ApplyCommitted 互斥
up_to = last_applied_（拍在“已应用”的点）
up_to <= store->LatestIndex() → 幂等返回
term = (up_to == log_.BaseIndex()) ? 0 : log_.TermAt(up_to)
state_machine_->Serialize(state)
SnapshotStore::Save(up_to, term, state)     ← 失败则 persist_errors_++ 并返回 -1
更新 snapshot_index_/snapshot_bytes_/指标
log_.CompactTo(up_to)                       ← 内存前缀也丢掉
CompactWal(up_to)                           ← 最后才删 WAL 段
```

`log_.CompactTo(up_to)` 不能省：只删 WAL 段、内存还留前缀时，`next_index_[peer]` 永远大于 `BaseIndex()`，
leader 不会触发快照安装（`chunked_snapshot_test` 集群追平用例就是钉这个）。

#### 2.5.4 分块 `InstallSnapshot`（消息 12/13）

触发：`ReplicateOnce` 组包时发现 `log_.BaseIndex() > 0 && next_index_[peer] <= BaseIndex()` 且挂了 `snapshot_store_`。

leader 侧 `SendSnapshotToPeer`：

- 失败后 500 ms 节流；没有快照先 `TakeSnapshot`（`LoadSnapshotForSend`）；
- 按 peer 记 `snapshot_offset_`；换代（`snapshot_send_index_` 变）offset 归零；
- 每轮最多发 `snapshot_chunk_budget_` 块（默认 8 × 64 KiB），发不完记进度、下一轮续传；
- 全部发完才更新 `match_index_ = index`、`next_index_ = index+1`。

follower 侧 `InstallSnapshotChunk` 分三阶段：

| 阶段 | 锁 | 动作 |
|---|---|---|
| 1 校验 | `latch_` | term 检查、幂等（`last_index <= LastIndex()`）、范围、`Crc32(data)==chunk_crc` |
| 2 暂存 | `snapshot_stage_latch_` | 建 `incoming-<index>.part`；`offset != staged` 回 `next_offset`；按偏移追加 |
| 3 收尾 | `apply_latch_` → `state_machine_latch_` → `latch_` | 读回整份 state → `SnapshotStore::Save` → 再查幂等 → `Restore` → `ResetToBase` → `ResetAtBase` → 删 `.part` |

注意阶段 3 的顺序：**先让快照落盘，再切日志/状态机**；即使切日志前崩溃，重启时 `RecoverFromWal` 会发现快照与 WAL base 的关系仍然一致。

#### 2.5.5 P3 踩过的坑（面试可讲）

| 现象 | 根因 | 修复 |
|---|---|---|
| kill follower 再拉起，测试进程 terminate | `ReplicaServer` 析构只 `Stop()` 没 `StopRaft()`，留下 joinable 线程 | 析构里两个都收 |
| 集群测试里 follower 不触发快照 | `TakeSnapshot` 只回收 WAL，没压缩内存日志 | 增加 `log_.CompactTo(up_to)` |
| TSan 报 `SetSnapshotChunkBudget` 竞争 | 测试线程写、raft 线程读普通 int | 改成 `std::atomic<int>` |

### 2.6 P4：部署与运维

- `--check-config`（`ValidateConfig`）：端口/`metrics_port` 冲突、peers 重复、`node_id` 越界、状态机类型、
  `snapshot_interval_ms` 必须配 `snapshot_dir`、目录可写探测、磁盘余量；错误分 error/warning，适合放 systemd `ExecStartPre`。
- SIGTERM 停机顺序：

```text
SIGTERM → 停快照线程 → StopRaft（不再选举/心跳）→ Stop（关监听、join 所有 worker）
        → WalWriter::Stop（排空队列）→ exit 0
```

顺序的意义：先停“会继续写日志”的线程，再关连接，最后排空 writer；反过来的话，停机过程中还可能产生新写入而 writer 已关。

- `--bind`（默认 127.0.0.1）、`--peers id:host:port` 支持 DNS；`--log-json` 一行一个 JSON；
- 部署制品：`deploy/systemd/replicationd.service`、`deploy/k8s/`（headless Service + PVC + PDB + 探针）；
- `raftctl` 是“外部观察者”：`--status/--leader/--propose/--query/--snapshot/--wait-log/--wait-leader`，
  验收脚本不依赖被测进程自己的日志。

### 2.7 P5：证明它对（以及“只证明了什么”）

| 手段 | 做了什么 | 证明到什么程度 |
|---|---|---|
| 存储故障注入 `FaultyWalStorage` | 按调用次数注入 append/recover/reset/rewind 失败；`_Exit(9)` 模拟掉电 | append 失败不回 ACK；recover 失败拒启；快照失败不回收 WAL |
| 崩溃矩阵 `crash_matrix_test` | fork 子进程在 fsync 前/后、段边界 `_Exit(9)` | fsync 前只丢正在写的那条；fsync 后一条不少 |
| soak `verify_p5.sh` | 3 节点持续写 + 轮换 kill -9 | 20 s、ACK 244、三副本 `log=commit=244` |
| 网络故障 + 线性一致 | `NetworkFaults{partition, drop_every_nth, delay_ms}`；Wing & Gong 检查器 | 一段真实历史可线性化；不是“整个系统永远线性一致” |
| 进程级/内核级网络混沌 | `scripts/chaos/run_chaos.py`：3 个真实 `replicationd` + 6 条有向 TCP 代理（reset/blackhole/delay/jitter）；`netns_netem.sh` 的 netns/veth/tc netem（loss/reorder/duplicate）；`chaos-client` 2 写 2 读 100 ops + `lincheck`；SQL 单行表与 dedup | KV+proxy 7 场景 × 3 seeds = 21/21；netns 4/4（root）；SQL 4/4；真实 unknown e2e 仍为 0，SQL 仅 proxy 单行表 |
| DST `dst_sim.h` | 单线程事件队列 + 虚拟时钟/网络/磁盘 + 种子 | 协议模型内不违反选举安全/已提交一致性；**不是** `ReplicaServer` 本身 |

**DST 的突变校准**（最值得讲）：把“只能提交当前任期”关掉（`SetCommitAnything(true)`），
DST 必须在 80 个种子内抓到违规；抓不到就说明测试太弱。它抓到了。

**soak 里的 Raft 语义**：kill 过 leader 后，新 leader 要提交一条当前任期的新记录，才能把旧任期尾部一起带进 commit（§5.4.2）。
所以 soak 收尾要补“drain 提案”，否则 commit 会停在 acked 之前——这不是丢数据，是测试需要显式处理协议语义。

### 2.8 验收矩阵（把数字放回上下文）

| 类别 | 证据 | 结果 |
|---|---|---|
| 默认单测/集成 | `ci.sh --quick` / gtest | **58 target / 559 例（553 PASS + 6 SKIP；legacy 8/35 独立 job）** |
| Windows MinGW | `wal_log` 15、`snapshot_state` 10、`chunked` 5、`fault` 4、`startup` 6、`linearizability` 14 等 | 全过（POSIX-only 为空跑） |
| 全量 CI | build/unit/layer/docs/format/online backup/p6/pitr/chaos smoke/stress×10/ASan/TSan/UBSan/Valgrind/coverage | 全绿；TSan 0 races |
| 覆盖率 | lines | **84.7%（7890/9317）**，只统计 `src/replication`，门禁 ≥83.7% |
| 网络混沌（KV+proxy） | 7 场景 × 3 seeds | **21/21 PASS**（healthy/kill-follower/kill-leader/partition-follower/isolate-leader/split-brain-1-vs-2/delay-jitter） |
| netns + tc netem | healthy/delay-jitter/loss-reorder-dup/isolate-leader（root） | **4/4 PASS**；isolate-leader 用 `election_timeout=3000ms`，RTO ≈10.5s |
| SQL 混沌 | healthy/kill-leader/isolate-leader/dedup（proxy） | **4/4 PASS**；dedup `COUNT(*)=100`、重放 5/5；SQL 不支持 netns 后端 |
| 多进程 demo | 3 follower × 70 条（kill/restart 一次） | 70/70/70 |
| 对称 demo | 3 节点 × 71 条（kill/restart node 1） | 71/71/71 |
| 快照追平 | 分区后重启 follower，自动分块安装 | 951 ms（改造前版本；新报告用 201.5/124 ms，注意场景） |
| P4 演练 | SIGTERM / kill -9 / 滚动重启 / 备份恢复 | exit 0；恢复 `log=30` |
| 线性一致性 | 真集群 + 分区/丢包历史 | 通过（485 ms） |
| DST | 40 种子 × 30 步 + 突变校准 | 全部通过；突变 80 种子内被抓 |

> 讲数字的规矩：**先说条件，再说数字，最后说它不能证明什么。** 例如“58 target / 559 例是默认 gtest 在 Linux 上的计数（其中 6 个 SKIP），
> 它证明这些用例覆盖的行为没回归，不证明没有未知 bug。”

---

## 3. 当前 SQL 复制 MVP

> 这一节只讲**仓库里真实存在的那条 SQL 链路**。它不是“BusTub SQL 透明复制”，
> 也不是计划中的 WAL 记录级复制；它是**命令级 SQL 复制 MVP**。先把边界说清楚，再讲机制。

### 3.1 两个进程系统 + 一个 harness，不要混成一条链

| 系统 | 进程 | Raft 状态机 | 数据 | 入口 |
|---|---|---|---|---|
| 复制层（P0–P5） | `replicationd` | `KvStateMachine` / `LogPrefixStateMachine` | KV 或日志前缀 | `raftctl`、demo |
| SQL 复制 MVP | `bustub-replica` | `SqlCommandStateMachine` | BusTub 整库（表/索引/catalog） | `bustub-sql-client` |
| 进程内 harness | 测试/`replication-demo` | `ReplicatedWal` + BusTub `LogManager` | 进程内模拟多数派 | C++ 测试 |

复制层与 SQL MVP 共享 `ReplicaServer`、`TcpTransport`、`WalLog`、`SnapshotStore`；harness 走 `ReplicatedWal` + BusTub `LogManager`，不经过网络。三者**数据路径不同**：

```text
复制层：  KV key/value ──Raft──▶ KvStateMachine::Apply
SQL MVP： SQL 文本 ──Raft──▶ SqlCommandStateMachine::Apply ──▶ BusTub 执行器
harness： LogRecord ──进程内多数派──▶ ReplicatedWal（不经过网络）
```

**面试口径**：“复制层和 SQL 复制是两条链路；SQL 复制复用了复制层的 Raft/日志/快照设施，
但复制对象是 SQL 命令，不是 WAL 记录。两者目前没有合成一套‘SQL 透明复制’。”

### 3.2 端到端写路径

```text
bustub-sql-client
  │  --ports / --read-follower / --auth-token
  ▼
bustub-replica（任意节点）SetSqlHandler 注册的 handler
  │  state_machine->Fenced()? → 返回 "node fenced: ..." 错误
  │  txn_id 校验（TXN_MISMATCH）
  │  IsReadOnlySql? → 本地执行（不进 Raft）
  │  写：SqlCommand{kSql, origin, request_id, sql}.Encode()
  ▼
ReplicaServer::Propose(payload)         ← 多数派提交才继续
  ▼
SqlCommandStateMachine::ExecuteLeaderSql(command)
  │  成功：写进 executed_requests_/results_，返回 SQL 输出
  │  失败：FenceLocked("leader execute failed after commit: ...")
  │        再 Propose 一条 kFence 日志，让 follower 也 fence
  ▼
follower：SqlCommandStateMachine::Apply(entry)
  │  空 payload（leader no-op）→ 忽略
  │  kFence → FenceLocked(reason)
  │  已 fence → 忽略
  │  RecordCommandLocked（seen_requests_ 去重）
  │  request_id 已执行 → 跳过（幂等）
  │  ExecuteLocked(sql) → 成功则 executed_requests_ + results_；失败则 fence
```

关键代码：

| 动作 | 函数 | 文件 |
|---|---|---|
| SQL RPC 分派 | `ReplicaServer::HandleSql` / `SetSqlHandler` | `src/replication/tcp_transport.cpp`、`tools/bustub-replica/main.cpp` |
| 写命令 | `ReplicaServer::Propose` | `src/replication/tcp_transport.cpp` |
| leader 执行 | `SqlCommandStateMachine::ExecuteLeaderSql` | `src/bustub_replica/sql_state_machine.cpp` |
| follower 执行 | `SqlCommandStateMachine::Apply` | 同上 |
| 去重 | per-client 窗口（`max_seq/watermark/recent`）+ `seen_requests_` | 同上 |
| fence | `FenceLocked` / `Fence` / `Fenced` | 同上 |
| SQL RPC | `kSqlQuery=21` / `kSqlQueryReply=22`，`TcpTransport::SqlQuery` | `src/replication/tcp_transport.cpp` |

### 3.3 命令 envelope：一个自描述的小格式

```text
SQLC(4) | version(4)=2 | kind(1) | origin_node(4) | request_id(8) | sql_len(4) | crc(4) | sql
```

- 固定头 29 B，小端；`crc` 只覆盖 SQL 字节（不是整个 envelope，字段完整性由长度/版本/边界校验兜底）；
- `kind = kSql | kFence`；`sql_len` 上限 4 MiB（`kSqlCommandMaxBytes`）；
- `request_id` 在**同一 client 内单调唯一**（`client_id + request_id` 才是幂等键）；不同 client 的同号请求视为不同请求；
- `Decode` 是 all-or-nothing：magic/version/长度/CRC 任一不合法就返回 `nullopt`，状态机遇到解码失败直接 fence。

### 3.4 读路径：默认读、ReadIndex 读、follower 读

SQL handler 的读分支（`tools/bustub-replica/main.cpp`）：

```text
if request.request_read_index:
    server.Query(QueryRequest{term=0,key=""})   ← 显式取读点
elif IsReadOnlySql(request.sql):
    read_policy == kLeaderReadIndex:
        role != LEADER → NOT_LEADER
        server.Query(空 key) → read_index
        再校验 role/term 仍是 leader → ExecuteLocalSql
        （默认策略）
    read_policy == kLeaderStale:
        ExecuteLocalSql（显式 stale=true）
    read_policy == kFollowerReadIndex / min_apply_index > 0:
        等 LastApplied() >= min_apply_index（最多 2 s）→ ExecuteLocalSql
else:
    写/事务路径（Propose → Apply/ExecuteLeaderSql → fence on failure）
```

读语义要分三档说（很重要）：

| 读法 | 代码路径 | 保证 | 不能声称 |
|---|---|---|---|
| 默认 SQL 读（Step 1 后） | leader 上 `server.Query` 取 `read_index`，再执行 SQL | 读点由严格 ReadIndex 确认，执行前再校验 role/term；follower 返回 `NOT_LEADER` | “任意 follower 默认读都新鲜” |
| `--stale-read` | `ExecuteLocalSql`，`stale=true` | 显式旧读，不做读点确认 | “stale 也是线性一致” |
| `--read-follower` | 先向 leader 取 `read_index`，再带 `min_apply_index` 读 follower | follower 等到 `last_applied >= read_index` 再读；读点来自 leader 的严格 ReadIndex | “follower 读永远可用”（未追上返回 `not_ready`） |

> **Step 1 之后，默认 SELECT 不再是本地旧读**：client 默认 `kLeaderReadIndex`，服务端取 ReadIndex 后执行；
> follower 默认读返回 `NOT_LEADER`，只有 `--stale-read` 才本地旧读。
> 仍然不能声称“所有副本的任意读都线性一致”：follower 必须有显式读点，事务读还要等 Step 2 的 read_ts 绑定。

### 3.5 多语句事务：同会话、按序复制、切主有 promotion abort 但未完整恢复

实现方式（`SqlCommandStateMachine::txns_` + `ExecuteSqlTxn`）：

- 客户端 `BEGIN` 生成 `txn_id`，server 用 `txn_manager_->Begin()` 建本地事务；
- 每条语句是一条独立 Raft 日志：`kBegin` / DML / `kCommit` / `kAbort`；
- follower 按相同顺序在本地 `txns_` 表建同名事务并执行，不依赖全局 managed txn；
- `BEGIN`/DML/`COMMIT` 都带 `txn_id`；`CurrentTxnId()` 返回 `txns_` 的键；
- 实测：`BEGIN` + 两条 INSERT + `COMMIT` + SELECT → 两行可见；`snapshot index=6`。

**边界（必须主动说）**：

1. `--sql` 一次性进程不能跨进程保持事务，必须交互式客户端或同进程脚本；
2. promotion monitor 在新 leader 发现遗留 open txn 时，会对每个 `ActiveTxnIds()` 追加一条 `kAbort` 命令；
   但 `AbortOpenTxn()` 本身不是主路径，也没有“客户端按 txn_id 查询提交结果并重放”的完整恢复链路；
3. 跨切主已完成状态查询/COMMIT 重试幂等；active session 不快照（恢复后需重建会话）；status 窗口/TTL 未做；
4. 长事务会阻塞物理快照：`Serialize` 检测到非空 `txns_` 直接拒绝拍快照（这是保护，不是 bug）。

### 3.6 物理快照：catalog + DB 文件 + index root

Step 3 后 `SqlCommandStateMachine::Serialize` 生成的是**物理快照**：

```text
SQP3(4) | version(4)=3
+ catalog_size(4) + catalog bytes
+ index_ddl_count(4) + { CREATE INDEX ... }
+ db_size(8) + raw bustub.db bytes
+ request_count(4) + { request_id, cached output }
```

- `catalog` 由 `Catalog::SerializeCheckpoint` 生成：表名、root page id、列名/类型/长度；
- `db_bytes` 是 checkpoint 期间 `CheckpointManager::BeginCheckpoint`（quiesce + ForceFlush WAL + FlushAllPages）后读出的原始 DB 文件；
- `index_ddl` 用于恢复时重建索引（`BPlusTreeIndex` 没有 root 重开接口，选择重建而不是伪造 root）；
- `SerializeToFile/RestoreFromFile`：DB 文件按 1 MiB 块流式写/读，不再把整份 DB 放进内存；`SnapshotStore::SaveFromFile` 直接发布 state 文件；
- `Restore`：写回 DB 文件 → 新建 `BusTubInstance` → `Catalog::RestoreCheckpoint` 按 root/header 重新打开表和索引 → 扫表恢复 `last_commit_ts` → 恢复 per-client 去重窗口（SQP6）；
- 旧的 `SQLS` v2 逻辑 SQL dump 仍保留为 fallback（兼容旧快照/快速调试）；
- `SqlCommand::Decode` 保留 v2 兼容分支：旧 Raft WAL 里的 `SQLC v2` 命令仍可 decode，不会升级即 fence。

**持久化真相**仍然是 **Raft 日志 + 快照**：进程启动时 `RecreateDbLocked()` 建空库，
由 `RecoverFromWal` 的“快照 Restore → WAL 尾部重放”恢复；物理快照只是更快、更接近页级状态，
不是“把 `.db` 当唯一真相”。

### 3.7 Fence：commit 之后执行失败怎么办

问题：Raft 已经提交（多数派持久化），但 leader 的 SQL 执行失败（类型错误、磁盘错误、内部断言……）。
命令级复制没有可靠的 undo，若 follower 执行成功而 leader 失败，副本会静默分歧。

当前实现（✅ 最小集）：

```text
ExecuteLeaderSql 失败
  → FenceLocked(reason)（写内存 + FENCE 文件 + error 日志 + metrics）
  → Propose(kFence) 让 follower 也 fence（尽力而为；不保证一定提交）
后续请求：handler 先检查 Fenced()，直接返回 "node fenced: ..."
重启：构造函数检测 FENCE 文件 → fenced
readyz：fenced 时 503
运维：scripts/linux/rebuild_sql_replica.sh（停进程/备份/空节点重建/等快照追平）
      scripts/linux/watch_fenced_sql_replica.sh（轮询 readyz 自动重建）
```

**两个必须知道的实现边界**：

1. `FenceLocked` 只写文本 reason 到 `<db_path 父目录>/FENCE`，不是 JSON；`Restore()`（启动恢复/InstallSnapshot）
   **不会**清 fence；只有显式 `Reset()`（重建）才清 FENCE。因此 FENCE 在重启和装快照后都会保留，
   必须走 `rebuild_sql_replica.sh` / operator 清数据重建，不能靠重启或装快照“自动复活”。
2. 当前所有执行失败都 fence，粒度太粗：语法/类型/约束错误本应返回 SQL 错误并 abort，而不是让整节点停服。
   [七个缺口-具体解决方案.md](../七个缺口-具体解决方案.md) 给出了 `error_class` + 分类处理的方案（📐），未实现。
3. **fenced 状态只影响 SQL 层**：Raft 层仍会让该节点参与选举/投票，因此它仍可能成为 Raft leader，但 SQL 请求会被拒绝；生产化需要“fenced 节点退出选举/被摘除”，当前未实现。

### 3.8 去重：`(client_id, request_id)` 是有界窗口里的幂等键

- leader：`ExecuteLeaderSql` 先查该 client 的去重窗口；`recent` 命中返回缓存输出；`<= watermark` 只回成功空输出（输出可能已 GC）；否则执行并登记；
- follower：`Apply` 先 `RecordCommandLocked`（`seen_requests_` 只防历史重复），再查同一窗口，命中跳过；
- GC：每个 client 记 `max_seq`、`watermark`、`recent`；窗口 4096；只有 `(watermark, max_seq]` 连续无空洞时才推进 watermark——纯状态判定，保证各副本一致；
- 快照：SQP6 写入 `max_seq / watermark / recent / completed_txns_`；SQP5 及更早快照迁移到空 client；
- 边界：窗口外重试返回“已执行 + 空输出”，不重复执行；客户端跳号会暂缓 GC，内存暂时超窗口但正确性不受影响。

测试：`DuplicateApplyIsIdempotent`、`LeaderDuplicateRequestUsesExecutedCache`、`SnapshotRestoreKeepsRequestDedup`、
`DedupWindowBoundsMemory`、`DedupSnapshotKeepsWatermark`、`DedupClientIsolation`。

### 3.9 SQL MVP 阶段状态（与 `SQL复制MVP实现说明.md` 对齐）

| 阶段 | 内容 | 状态 |
|---|---|---|
| P0 | SQL command envelope（magic/version/kind/origin/request_id/len/CRC） | ✅ |
| P1 | leader 写：Raft 多数派 commit 后才执行 | ✅ |
| P2 | follower 按序执行 SQL；表/索引由执行器维护 | ✅ |
| P3 | SQL RPC + leader hint + 客户端重试；kill leader 验证 | ✅ |
| P4 | 物理快照（catalog + DB 文件 + 索引重建） + request 去重表 + InstallSnapshot | ✅ |
| P2.x | commit 后执行失败 fence（`kFence` 日志 / 节点拒绝服务） | ✅ 最小集 |
| P2.y | request_id 去重入快照 | ✅ |
| P3.x | 多语句事务命令（同会话 BEGIN/DML/COMMIT） | ✅ 单会话 |
| P4.y | SQL `/metrics`、`/readyz`、FENCE 文件、follower ReadIndex | 🟨 `/readyz` 只看 fence，apply-lag 门限未接 |
| P3.z | SQL RPC `--auth-token` | ✅ 复用 `kAuth` 握手 |
| P4.x | 快照从命令日志升级为物理快照（SQL dump fallback） | ✅ |

### 3.10 与“目标方案”的差距（一句话版）

- **已实现**：命令级 SQL 复制、leader hint/重试、同会话事务、逻辑 dump 快照、request_id 去重、fence 最小集、token 认证、follower ReadIndex。
- **方案**：StorageLogRecord（存储操作级日志）、index/catalog WAL、完整 session manager/客户端恢复（promotion abort 基础已有）、物理 checkpoint、生产级 fence operator、mTLS、PITR。
- **不能声称**：SQL 透明复制、WAL 记录级复制、生产级分布式事务、任意读线性一致、自动故障自愈。

---

## 4. 快照、ReadIndex、lease、认证、备份

> 这五块是“从能跑走向可运维/可证明”的关键增量，也是最容易被面试官逐行追问的地方。
> 每块都给出：机制 → 代码 → 测试 → 边界。

### 4.1 状态机快照（v2 世代目录）

**目录格式**：

```text
<snapshot-dir>/snap-<last_index>/MANIFEST    # version=2, last_index, last_term, state_bytes, state_crc
<snapshot-dir>/snap-<last_index>/state.bin
```

**原子发布链**（`SnapshotStore::Save`）：

```text
mkdir snap-N.tmp（先 remove_all 清残留）
→ state.bin: write + fflush + fsync
→ MANIFEST: write + fflush + fsync
→ fsync(tmp 目录)            # 让“两个文件存在”可见
→ rename(tmp, snap-N)        # 原子发布一代
→ fsync(父目录)
→ CleanupOlderThan(Scan())   # 默认保留最近 2 代
```

**加载**（`SnapshotStore::Load` → `ReadGeneration`）：只认最新一代；校验 `version==2`、目录名与 `last_index` 一致、
`state_bytes` 与实际长度一致、`Crc32(state)==state_crc`；任何一项失败都返回 false，**不退回旧代**。
`CleanupBroken` 清理 `*.tmp` 和缺 MANIFEST 的目录。

**测试**：`snapshot_state_test`（10 项）覆盖状态机闭环、KV 压缩比、存储读写/保留两代/CRC 损坏/缺 MANIFEST/半截 tmp/
目录名不匹配、v1→v2 迁移、服务端“提交→快照→回收→重启恢复”、快照后尾部重放。

**边界**：

- 全量序列化进内存（`TakeSnapshot` 的 `std::vector<char>`；发送端也 `Load` 整份 state），GB 级状态会 OOM（性能债 U8）；
- 保留代数硬编码 2 代、无总大小上限；
- 没有 fuzzy checkpoint：`TakeSnapshot` 用 `state_machine_latch_` 把 Apply 与 Serialize 互斥，停写窗口随状态大小增长。

### 4.2 分块安装：三个阶段的顺序为什么不能变

`InstallSnapshotChunk` 的收尾阶段顺序是：

```text
SnapshotStore::Save(last_index,last_term,state)   ← 先让快照落盘
→ apply_latch_ 内再确认 last_index <= LastIndex()（安装期间被正常复制追上则幂等收尾）
→ StateMachine::Restore(state)
→ 锁内 ResetToBase / commit=persisted=last_applied=wal_base=snapshot_index=last_index
→ wal_writer_->ResetAtBase(last_index, {})
→ 删 .part
```

为什么不能反过来：如果先切日志/状态机、后写快照，中间崩溃会丢掉“已经切到新 base”的那一截；
先 Save 再切，重启时 `RecoverFromWal` 会发现快照与 WAL base 关系一致（快照 index ≥ WAL base）。

**分块参数**：64 KiB/块、offset + 每块 `chunk_crc`、`next_offset` 断点续传、每轮预算默认 8 块。
**失败语义**：坏块拒绝且不写盘；网络失败节流 500 ms；未收满返回 `success=true, installed=false`；最后一块 Save/Restore
失败则不重置本地日志/状态机。

**测试**：`chunked_snapshot_test`（6 项）：分块安装、乱序续传、坏块拒绝、幂等重装、装完继续追加+重启、
3 节点集群自动追平（leader 预算设为 1 块/轮）。

### 4.3 严格 ReadIndex：读时刻的多数派确认

**旧实现的缺口**：`Query` 用“最近 `2×election_timeout` 内有 ACK 的 peer 数 ≥ quorum”判断自己还是 leader。
分区后的旧 leader 在 `last_ack_` 未过期时仍可能返回旧值——这是真实的线性一致缺口。

**现在的流程**（`ReplicaServer::Query`）：

```text
锁内：
  term 处理；role != LEADER / state_machine == nullptr → 失败
  current_term_committed_ == false → 失败（no-op 还没提交，commit_index 可能不含旧任期已提交条目）
  read_index = commit_index_；last_index/last_term = 日志尾
锁外（strict ReadIndex，除非 lease 快路径）：
  向每个 peer 发一轮空 AppendEntries（当前 term；prev=last_index/last_term；leader_commit=read_index）
  统计同 term 回复：acks ≥ quorum 才算读时刻仍是 leader
  reply.term > term → 立即退位，读失败
  acks < quorum → 读失败（fail closed）
锁内：再次确认 role/term 未变，取最新 commit_index_ 作为 read_index
锁外：等 LastApplied() >= read_index（1 ms 轮询，最多 2 s，超时失败）
state_machine_latch_ 下 Query(key)
```

要点：

- **读点取“重新确认后的最新 commit”**，不是发起时那个，避免读点落后于已确认的提交；
- **fail closed**：宁可返回失败，也不返回可能过期的值；
- 读时刻心跳不携带 entries，不改变 follower 日志，只确认 leadership；
- 与“最近 ACK 近似”的区别：后者是**历史窗口**，前者是**读时刻证明**。

测试：`MultiNodeTest.LeaderNoopCommitsBeforeRead`、`MultiNodeTest.ReadIndexRejectsStaleLeaderAfterPartition`、
`cluster_faults_test`（分区/丢包历史交给线性一致检查器）。

### 4.4 leader no-op 与可选 lease

**no-op**（已实现，严格 ReadIndex 的前置）：

- 新 leader 当选后 append 一条当前任期空 payload `WalEntry`，持久化并复制；
- `AdvanceCommitLocked` 在 `commit > base && TermAt(commit)==current_term_` 时置 `current_term_committed_ = true`；
- `Query` 在 `current_term_committed_ == false` 时直接失败；
- `ReplicateOnce` 推进 commit 后调 `ApplyCommitted()`，保证 no-op 被 apply，读点等待不会超时；
- SQL 状态机对空 payload 直接忽略（`SqlCommandStateMachine::Apply` 第一行），不会污染用户状态。

**lease**（🟨 已实现、默认关闭）：

| 项 | 内容 |
|---|---|
| 开关 | `--lease-read`，默认关 |
| 安全条件 | `lease_duration + max_clock_drift + RTT_margin < election_timeout`；启动时校验，默认 `150+20+20 < 300` |
| 续约 | `ReplicateOnce` 每轮统计同 term ACK，达到 quorum 且 term 未变 → `lease_expiry = now + lease_duration` |
| 读快路径 | lease 有效 + `current_term_committed_` + term 未变 → 本地读 `commit_index`，不发 RPC |
| 回退 | lease 过期/刚当选/更高 term/CheckQuorum 失多数派/退位路径 → 回退严格 ReadIndex |
| 指标 | `raft_lease_valid`、`raft_lease_renewals_total`、`raft_lease_reads_total`、`raft_readindex_fallbacks_total` |

**边界**：lease 依赖**有界时钟漂移**假设；没有 NTP/不能接受该假设时必须保持默认关闭。lease 不是“省略确认”，
而是“用时间上界替代读时刻 RPC”，前提一旦不成立就会错。

### 4.5 follower read 协议

```text
Client(read_policy=follower_read_index)
  1. 向 leader 发 request_read_index → leader 走严格 ReadIndex，返回 read_index
  2. 向 follower 发 SQL 读，携带 min_apply_index=read_index
  3. follower 等 last_applied >= min_apply_index（最多 2 s）
  4. 未追上 → not_ready=true（客户端应重试/换节点）；追上 → 本地执行只读 SQL
```

字段：`SqlRequest.request_read_index`、`SqlRequest.min_apply_index`、`SqlReply.read_index`、`SqlReply.applied_index`、
`SqlReply.not_ready`。指标：`sql_follower_read_total`、`sql_follower_not_ready_total`。

**边界**：只读 SQL；follower 仍可能落后（返回 `not_ready`）；默认 leader 读已走 ReadIndex，follower 读必须显式带读点；没有 lease-based follower read。

### 4.6 认证：共享密钥是最小集，不是 mTLS

| 项 | 实现 | 边界 |
|---|---|---|
| RPC 认证 | `--auth-token`；新连接第一帧必须是 `kAuth=18`；常量时间比较；错误/缺失直接关连接 | token 在 TCP 明文传输，可被嗅探/MITM；不能替代 mTLS |
| 指标面 | `--metrics-bind` 默认 `127.0.0.1`（原来 `INADDR_ANY`） | 容器/远端抓取要显式 `0.0.0.0` |
| 故障注入 RPC | `--allow-fault-rpc` 默认关闭 | 演示/测试才开 |
| SQL RPC | `bustub-replica --auth-token` / `bustub-sql-client --auth-token` 复用同一握手 | 没有 RBAC、审计、租户隔离 |

**不能声称**：“已做安全认证”。准确说法是“有共享密钥 token + 指标回环 + 危险 RPC 默认关闭；
无 mTLS/RBAC/证书轮换，流量明文；token 走命令行会进进程列表/历史，生产应改配置文件/secret 注入”。

### 4.7 在线快照备份（MVP，不是 PITR）

```text
raftctl --snapshot
  → TcpTransport::TakeSnapshot（kTakeSnapshot=19）
  → ReplicaServer::TakeSnapshot() → StateMachine::Serialize → SnapshotStore::Save
  → 返回 index/bytes
backup_snapshot.sh
  → 等 snap-<index>/MANIFEST → 复制不可变世代到备份目录
  → Python 校验 state_bytes/state_crc → 写 backup.meta（index/bytes/时间/边界）
restore_snapshot.sh
  → 校验 backup.meta + snap-<index> → 复制到目标 snapshot 目录 → 目标节点从快照 base 启动
```

- 实测：3 节点写 10 条 → 备份 → 覆盖写 → 恢复单节点 → 查 `k0=v0`；`backup: MANIFEST 校验通过 index=10 term=2 bytes=124`；
- **RPO = 最后快照/WAL 归档点**：有 `--archive-dir` WAL 归档和 `pitr_restore.sh` 精确 target 截断；没有内置对象存储/S3、没有真实集群端到端演练；
- `--snapshot` 是管理 RPC，会阻塞该连接 worker 一段时间（序列化+落盘），不是高频接口；
- 恢复的新节点 WAL 目录为空，从快照 base 开始；要回到原集群需按正常复制/快照安装追平。

### 4.8 读语义矩阵（把“一致性”说清楚）

| 场景 | 读法 | 一致性 | 证据/代码 |
|---|---|---|---|
| 复制层 KV，leader | `Query`（严格 ReadIndex） | 线性一致（在读时刻多数派确认 + 等 apply） | `ReplicaServer::Query`、`multi_node_test` |
| 复制层 KV，leader + lease | `Query` lease 快路径 | 依赖有界时钟漂移；默认关闭 | `LeaseValid`、`multi_node_test.LeaseReadFastPath...` |
| 复制层 KV，follower | 无内建 follower read | 不提供；只有 leader 回答 | `Query` 的 `role_ != LEADER` 分支 |
| SQL，默认读 | leader 取 `read_index` 后执行 SQL | 读点由严格 ReadIndex 确认；follower 返回 `NOT_LEADER` | SQL handler + `SqlReadPolicy` |
| SQL，`--stale-read` | `ExecuteLocalSql` | 显式旧读，不做读点确认 | `SqlReadPolicy::kLeaderStale` |
| SQL，follower ReadIndex | 先取 read_index，再等 `min_apply_index` | 读点一致；未追上返回 `not_ready` | `SqlRequest.min_apply_index` |
| SQL，leader 写后读 | `Propose` 返回前 `ApplyCommitted` | 通常可读己写；默认读现已带 ReadIndex | `ReplicaServer::Propose` 末尾 |

---

## 5. 事务 / 物理 checkpoint / WAL 记录级缺口

> 这一节是“下一阶段要做什么”的证据基础。**方案就是方案**，不能混进“已实现”里讲。
> 推荐先读 [七个缺口-具体解决方案.md](../七个缺口-具体解决方案.md) 和 [架构设计-BusTub与复制层融合方案.md](../架构设计-BusTub与复制层融合方案.md)。

### 5.1 现状：单机事务与 WAL 的底座

| 能力 | BusTub 现状 | 与复制层的关系 |
|---|---|---|
| MVCC/事务 | `src/concurrency/transaction_manager.cpp`、`watermark.cpp`；`read_ts_/commit_ts_`、undo 版本链、Abort/GC | `bustub-replica` 用 `EnableManagedTxn` 复用，但 `commit_ts_` 仍是本地分配 |
| 锁 | `LockManager` 进程内 | 跨副本不共享；切主后锁状态不存在 |
| 本地 WAL | `src/recovery/log_manager.cpp`、`log_record.h`、`log_recovery.cpp` | `AttachReplicatedWal` 只接进程内 harness；网络复制不经过它 |
| 索引/catalog | B+Tree 页、catalog 在内存/磁盘；`LogRecovery` 主要 redo table heap | 索引页/catalog 没有完整 WAL，follower 不能只靠 redo 保持一致 |
| checkpoint | 课程主路径没有完整整库 checkpoint | 复制层的 `SnapshotStore` 是状态机序列化，不是物理页 checkpoint |

**五个最难的坑**（来自架构设计，面试高频）：

1. **索引没有完整 WAL**：只 redo table heap，follower 索引会不一致；
2. **双 WAL**：BusTub 本地 WAL + Raft `WalLog`，双 fsync、双恢复点，谁是真相不明确；
3. **执行与日志顺序**：先改 BufferPool 再异步复制，切主时会出现“客户端看到成功但多数派没有”；
4. **事务/锁/MVCC 切主恢复**：未提交事务的锁/undo/脏页不会自动消失；
5. **SQL 快照/DDL/索引的原子发布**：快照必须对应确定的 applied index，目录里 catalog/表页/索引必须同一代。

### 5.2 七个缺口：状态与优先级

| # | 缺口 | 当前状态 | 优先级/预计 |
|---|---|---|---|
| 1 | WAL/存储操作级复制（替代 SQL 命令级） | 📐 设计完成，未改代码 | 难度最高，4–8 周；最后做/并行研究 |
| 2 | fence 自动摘除/重建 | 🟨 FENCE 文件/readyz/metrics/两个脚本已落地；K8s controller 集成未做 | 中，1 周 |
| 3 | 事务 session / 切主自动 abort | ✅ 显式 per-txn map、client session、txn_id、promotion abort、commit_ts 派生、completed status 进快照、状态查询/COMMIT 重试幂等；active session 不快照 | 中 |
| 4 | 物理 checkpoint（替代逻辑 SQL dump） | ✅ 核心完成：catalog + DB 文件、文件流式快照、index root 重开、WAL 归档、精确 target 的 WAL 截断 | 对象存储仍需外部适配 |
| 5 | SQL RPC 认证/mTLS | 🟨 `--auth-token` 最小集；无 mTLS/RBAC | 低（token）/1–2 周（mTLS） |
| 6 | follower ReadIndex | ✅ 协议/服务端/客户端已做；读策略 API 未做 | 中，1–2 周（原计划） |
| 7 | SQL 指标/trace | 🟨 metrics/readyz 已有；trace/告警/仪表盘未做 | 低–中，2–4 天 |

> 顺序建议：先把 5/7/2 做成“可运维”，再补 6/3，最后做 4/1。不要先做 1：它同时要求 index/catalog 日志、事务、快照三件事就绪。

### 5.3 缺口 1：WAL / 存储操作级复制（📐）

**为什么不能直接用命令级**：SQL 文本复制依赖执行确定性（优化器/并行/时间/随机数/自增），
一旦执行结果不同，表可能不同；当前 fence 只是“发现后停服”，不是修复。

**两条升级路线**：

| 路线 | 复制对象 | 优点 | 缺点 |
|---|---|---|---|
| A. 存储操作级逻辑日志 | `Insert/Delete/Update + RID + index deltas + DDL` | 不依赖 SQL 执行确定性；索引可增量维护 | 需要扩展 BusTub 日志/执行器 |
| B. 原始 WAL 记录级 | BusTub `LogRecord` 字节 | 复用 ARIES/`LogRecovery` | 索引页不在 WAL；catalog 不持久；失败回退复杂 |
| C. 物理页复制 | page/文件 | 简单 | 不是 Raft 日志语义；torn page/切主难 |

**推荐 A** 的数据结构（文档里的方案草图）：

```cpp
enum class SqlLogOp : uint8_t {
  kTxnBegin, kTxnCommit, kTxnAbort,
  kInsert, kDelete, kUpdate,
  kNewPage, kCreateTable, kCreateIndex,
};
struct StorageLogRecord {
  uint32_t version;
  SqlLogOp op;
  int64_t txn_id;
  uint32_t table_oid;
  RID rid;
  std::string tuple_bytes;               // 新 tuple（或删除的旧 tuple）
  std::vector<IndexDelta> index_deltas;  // index_oid + key + RID
  std::string ddl_sql;                   // kCreateTable/kCreateIndex
};
```

**执行顺序（关键）**：推荐 `log-before-apply`——leader 先把 `StorageLogRecord` 提交到 Raft，多数派 commit 后再 apply
（leader + follower），最后返回客户端。难点是 BusTub 执行器当前“边执行边改表”，需要改成“先产生日志/或先执行到 pending”。

**代码落点（方案）**：`log_record.h`、`log_recovery.cpp`、`table_heap.*`、`insert_executor.cpp` 等、
`sql_state_machine.cpp` 替换为 `StorageLogStateMachine`。

**验收**：同一事务在 leader/follower 产生相同表/索引状态（逐行 CRC）；索引扫描/唯一键/范围扫描一致；
崩溃任意点只有“已提交/未提交”，没有第三种。

### 5.4 缺口 3：事务 session 与切主恢复（🟨/📐）

**当前实现**：

- 客户端 `txn_id` 绑定：`SqlRequest.txn_id` 与 `SqlCommandStateMachine::CurrentTxnId()` 不一致 → `TXN_MISMATCH`；
- 事务命令作为独立 Raft 日志按序执行；
- promotion monitor 在新 leader 发现遗留 open txn 时，会向 Raft 追加 `ABORT;`，让所有副本 abort；
  `AbortOpenTxn()` 只是本地辅助；主路径是 promotion monitor + `kAbort` 命令。session manager/status 查询已做，active session 不进快照。

**方案要点**：

1. 服务端 session 模型：`client_id + txn_id + 最后一条 statement_id`，session 状态进 Raft 日志/快照；
2. 切主恢复：新 leader 扫描未提交事务 → 写 `ABORT` 日志（promotion monitor 已有单事务基础；完整 session/多事务扫描仍待做）；
3. 客户端重试幂等：`txn_id + statement_id` 去重，返回“已提交/已回滚/未知”三态，不能把 `UNKNOWN_COMMIT` 当失败重试；
4. BusTub 改造：`TransactionManager::running_txns_`/`Watermark` 要能按 apply 顺序推进；`commit_ts_` 不能各节点本地生成，
   应由 Raft log index/leader epoch 派生。

**不能声称**：“已支持分布式事务”。准确说法是“单会话多语句事务在副本间按序执行；新 leader 有 promotion abort 基础，
session map/status 查询/快照 completed 状态已做；active session 不进快照”。

### 5.5 缺口 4：物理 checkpoint（✅ 核心完成）

**逻辑 dump 的问题**：大库慢、占内存、不是页级一致快照；`BuildSqlDumpLocked` 遇到活动事务直接拒绝，也没有 checkpoint 屏障。

**目标目录格式（方案）**：

```text
checkpoint-<applied_index>/
  MANIFEST.json        # version, applied_index, epoch, catalog version, files[{path,bytes,crc32}]
  catalog.bin          # 表/索引 schema 序列化
  db/                  # DiskManager 数据文件（页）
  indexes/             # 若 B+Tree 索引文件独立
  state.bin/crc        # 可选：事务/去重表
```

**执行顺序（关键）**：

```text
1. checkpoint 屏障：停新写/排队；等活跃事务结束
2. ForceFlush LogManager；Flush 所有 BufferPool 脏页
3. 取 applied_index/epoch
4. 序列化 catalog
5. 复制 db 文件（copy/reflink/硬链接到不可变世代）
6. 生成 MANIFEST（文件列表 + CRC）
7. tmp → fsync → rename → 父目录 fsync
8. 通知 Raft 快照可用；之后才能 GC WAL
```

**InstallSnapshot 恢复（方案）**：暂停 apply → 收块到 `.part`（CRC/offset）→ 校验 MANIFEST → 原子替换 db/catalog →
重新打开 BusTub → `last_applied = applied_index` → 继续 apply 尾日志。

**大库优化**：后台 checkpoint + 双缓冲、reflink/LVM snapshot、分块限速/续传、保留 2 代 + 引用计数、增量 checkpoint（page LSN）。

**验收**：10 GB 级大表 checkpoint/恢复时间可接受；checkpoint 期间崩溃不产生半代快照；新节点装快照后数据/索引一致；
恢复后 `last_applied` 正确、WAL GC 安全。

### 5.6 缺口 2：fence 自动摘除/重建（🟨）

已落地：FENCE 文件、`/readyz` 503、`sql_fenced`/`sql_fence_total` 指标、`rebuild_sql_replica.sh`、
`watch_fenced_sql_replica.sh`。

方案/未做：

- K8s controller / operator 集成：检测 fence → 摘流量 → 停进程 → 备份/清数据 → 同 id/port 重建 → 装快照追平 → 清 FENCE → 重新加入；
- 错误分类：语法/类型/约束错误返回 SQL 错误并 abort，不 fence；只有非确定性/本地故障才 fence；
- 自动修复：当前没有，fence 就是“停止服务”，不是“自愈”。

### 5.7 ARIES 映射：论文机制 → 当前项目缺什么

| ARIES 机制 | 作用 | 当前项目状态 | 下一步 |
|---|---|---|---|
| WAL 先于数据页 | 崩溃后可 redo | 复制层有 WAL，但 SQL 路径是命令级；BusTub 本地 WAL 与 Raft WAL 双份 | 统一日志真相 |
| LSN / pageLSN | redo 幂等 | 复制层有 `lsn`（透传），BusTub 页有 LSN；没有按 pageLSN 跳过 redo 的 follower apply | 记录级 apply 时补 |
| Analysis/Redo/Undo | 恢复三阶段 | BusTub `LogRecovery` 有 redo 思路；index/catalog 不足；SQL 失败用 fence 而非 undo | 补 index/catalog 日志 + CLR |
| CLR | 回滚可恢复 | 无 | 事务级复制时补 |
| checkpoint（fuzzy） | 限制恢复时间 | 物理快照已落地（catalog + DB 文件 + 索引重建） | 大库流式/root 重开 |
| steal/no-force | 提交不必刷所有脏页 | BusTub 有 buffer pool/脏页，但复制层不涉及页 | 物理 checkpoint 时讨论 |

**结论**：ARIES 不是“再读一遍 WAL”，它要求**索引/catalog 日志、pageLSN 幂等、CLR、checkpoint 边界**四件套；
当前项目只完成了“日志格式 + 崩溃截断 + 状态机快照”，记录级复制仍是方案。

### 5.8 工程债清单（与优化评审对齐）

| # | 债 | 现状 | 影响 |
|---|---|---|---|
| U6 | `WalLog::AppendBatch` 每条记录 fsync（2026-12-11 已修复） | 整批 buffer、段内一次 fsync（跨段每段一次） | — |
| U8 | 快照/安装全量进内存 | `TakeSnapshot`、`SendSnapshotToPeer`、`InstallSnapshotChunk` 都整份读 | GB 级状态 OOM |
| U4 | `lsn_t`/Raft index 是 `int32` | 约 21 亿上限；按 10k/s 约 2.5 天（理论） | 生产不可接受，需 64 位 + 格式迁移 |
| U2 | 无成员变更 | `cluster_ports_` 只在启动时设置 | 不能 3→5 扩容/替换；强改数据目录可能双多数派 |
| U3 | 帧头版本 3 vs 能力版本 4 | 未知 type 直接关连接 | 滚动升级会断连；有兼容矩阵缺失 |
| C1 | `tcp_transport.cpp` 3000+ 行（当前约 3360；评测时约 2925） | 线协议/连接/Raft/客户端/快照混在一起 | 改一处牵动多处，review 困难 |
| U9 | 复制是串行 RPC | `ReplicateOnce` 在锁外逐个 peer 同步发送 | 死 peer 拖慢一轮心跳 |
| U7 | 轮询/固定 sleep | RaftLoop 10 ms、Propose/Query 1 ms 轮询 | 空闲 CPU、p99 受 tick 影响 |
| T1 | C++ 集群测试固定 3 节点（部分 N=5） | N≠3 的 C++ 集群用例少 | 扩容/成员变更缺回归 |
| U14 | 无 24h soak / 真实 ENOSPC/EIO | 20 s soak、故障注入是逻辑注入 | 长跑与磁盘错误覆盖不足 |

### 5.9 “已实现 / 部分 / 方案 / 不能声称”总表

| 能力 | 状态 | 可以怎么说 | 不能怎么说 |
|---|---|---|---|
| Raft 选举/复制/提交 | ✅ | 真 TCP 多进程，PreVote/CheckQuorum/快速回退/只提交当前任期 | “生产级 Raft”（无成员变更、无 pipeline、int32） |
| fsync-before-ACK | ✅ | follower 先 fsync 再 ACK；崩溃矩阵验证 | “RPO=0”（未覆盖 ENOSPC/EIO/24h/真实掉电） |
| 组提交 | 🟨 | WalFile 路径合并 fsync；WalLog 路径仍逐条 | “所有路径都组提交” |
| 分段 WAL + GC | ✅ | 懒切段、整段回收、段内回退、中间段坏拒启 | “在线扩缩容/段保留策略已做” |
| 状态机快照 v2 | ✅ | 世代目录 + MANIFEST + CRC + 原子发布 + 保留 2 代 | “物理 checkpoint/大库流式快照” |
| 分块 InstallSnapshot | ✅ | 64 KiB、offset/CRC/续传、三阶段安装、集群追平测试 | “任意大小快照都能装”（全量进内存） |
| 严格 ReadIndex | ✅ | 读时刻多数派心跳确认、fail closed、no-op 前置 | “所有副本的任意读都线性一致”（默认 leader 读已走，follower 读要显式读点） |
| leader lease | 🟨 | 可选快路径、默认关闭、有界时钟漂移假设 | “lease 默认开启/无时钟假设” |
| SQL 命令级复制 | ✅ | leader 多数派后执行、follower 同序执行、leader hint/重试 | “SQL 透明复制/WAL 记录级复制” |
| request_id 去重 | ✅ | 去重表进快照，重复请求不重复执行 | “跨节点分布式事务幂等” |
| 多语句事务 | 🟨 | 同会话 BEGIN/DML/COMMIT 按序复制；新 leader promotion 会追加 ABORT; | “切主自动 abort/重放已完整实现” |
| 物理快照 | ✅ | catalog + DB 文件 + index root + 去重表；文件流式；活动事务拒绝拍快照 | 内置对象存储/真实 PITR 演练 |
| fence | 🟨 | FENCE 文件/readyz/脚本/最小集 | “自动修复/自动摘除” |
| token 认证 | 🟨 | 共享密钥握手、指标回环、故障 RPC 默认关闭 | “mTLS/RBAC/加密传输” |
| 在线备份 | 🟨 | 快照备份/恢复 MVP，RPO=触发时刻 | “PITR/连续 WAL 归档/异地容灾” |
| 成员变更 | ⛔ | 明确未做，改节点数要清数据/重建 | “支持在线扩容” |
| 覆盖率/TSan | ✅ | 在测量条件下给出数字 | “证明没有 bug” |

---

## 6. 论文阅读路线：5 篇新论文与项目映射

> 读论文的目标不是“多读几篇”，而是每篇都能回答三问：
> **它解决我哪个缺口？核心机制是什么？代价/边界是什么？** 答不出来就还没读进去。
> 论文卡片在 `面试资料/06_分布式系统与论文/新论文_针对Step4-6/卡片/`，PDF 在同目录 `pdf/`；
> 总索引：`面试资料/06_分布式系统与论文/论文与卡片总索引.md`。
> 完整题库、卡片精读与面试表达整理见同系列第 4 篇 [04_面试与论文.md](04_面试与论文.md)；
> 本文只保留分布式/Raft 的代码映射与深水题，论文卡片的逐篇精读放在第 4 篇。

### 6.1 5 篇论文 → 项目缺口映射

| # | 论文（卡片） | 核心机制 | 对应项目缺口 | 能借鉴什么 | 不能照搬什么 |
|---|---|---|---|---|---|
| 1 | **Raft 博士论文**（`RaftThesis.md`） | 选举/复制/安全 + 成员变更/日志压缩/ReadIndex/客户端会话 | Step 3 读一致性、Step 6 日志压缩/成员变更 | no-op + ReadIndex 的理论依据；快照边界；成员变更与 session 的去重设计 | 论文有完整成员变更/会话，我们**没有**；不能把论文能力当项目能力 |
| 2 | **ARIES**（`ARIES.md`） | WAL、LSN/pageLSN、redo/undo、CLR、fuzzy checkpoint | Step 6 WAL 记录级 + 物理 checkpoint | 日志先于数据、pageLSN 幂等、CLR、恢复三阶段 | BusTub 索引/catalog 不在 WAL，不能只照搬 table heap redo |
| 3 | **Aurora**（`Aurora.md`） | log-as-database、6 副本/4 写 quorum、VDL、PITR、读副本 | Step 5 物理快照/日志复制形态 | “日志是真相、页是物化”的分层；备份/PITR 目标 | 云存储服务/专用硬件无法在单机项目复刻；quorum 层次不同（Raft 在日志层） |
| 4 | **FoundationDB**（`FoundationDB.md`） | unbundled、transaction logs、MVCC、storage servers、自动恢复 | Step 4 事务日志/恢复、Step 5/6 日志-存储分离 | 事务日志与存储分离后的恢复流程；read version 与快照读 | 它是 KV 事务系统，不是 SQL 引擎；不能替代 BusTub 执行器/索引 |
| 5 | **Calvin**（`Calvin.md`） | sequencer + 确定性事务 + 确定性锁 | Step 4/6 另一条路线（确定性复制） | “先定序、再确定性执行”的对照；解释为什么命令级复制要求确定性 | 要求预声明读写集/可预测执行，BusTub 执行器要大幅改造 |

### 6.2 读论文的正确顺序（2 周）

```text
第 1 周：
  Raft 论文第 5–7 章（图 2 / §5.4.2 / 快照 / ReadIndex）
  → ARIES §2–§4（WAL 规则、LSN、redo/undo、CLR、checkpoint）
  → 每篇写 1 页：解决哪个缺口、机制、代价、能落到当前哪个函数
第 2 周：
  Aurora（storage service、quorum、PITR）
  → FoundationDB（transaction logs、MVCC、recovery）
  → Calvin（sequencing、确定性执行）
  → 合成 1 页“我下一步选哪条路线，为什么”
```

读法：**三遍法**——第一遍只读摘要/图/结论（15 分钟）；第二遍读机制与协议图（1 小时）；
第三遍只读和你缺口相关的小节并做笔记（1–2 小时）。不要从第一页逐字读到最后一页。

### 6.3 Raft 论文/MIT 6.824 与项目代码对照

`面试资料/06_分布式系统与论文/MIT6.824_Raft_Lab六周学习手册.md` 把 Raft Lab 拆成六周；对照本项目：

| Lab（2026 版） | 主题 | 本项目对应代码/测试 | 差距/可补的点 |
|---|---|---|---|
| W1 | 论文精读 + 框架 | `raft_types.h`、`ReplicaServer` 字段、`RaftLoop` | 论文图 2 的五条规则要能逐条指代码 |
| Lab 3A | 选举 | `StartElection`、`Vote`、`prevote_test`、`election_test` | 本项目多了 PreVote/CheckQuorum；Lab 更强调随机超时/liveness |
| Lab 3B | 日志复制 | `Apply`、`ReplicateOnce`、`AdvanceCommitLocked`、`log_replication_test` | 快速回退/提交规则要能画图 |
| Lab 3C | 持久化 | `HardState`、`WalLog`、`durability_test`、`crash_matrix_test` | 本项目把日志持久化做进 WAL；Lab 只要求 persist term/vote/log |
| Lab 3D | 快照/裁剪 | `SnapshotStore`、`TakeSnapshot`、`chunked_snapshot_test` | Lab 官方建议整份快照；本项目做了分块+续传（更复杂） |
| Lab 4 | KV on Raft | `KvStateMachine`、`Query` 严格 ReadIndex、`idempotency_test` | 去重键从 `ClientId+RequestId` 对应到 `request_id`；读一致性对应严格 ReadIndex |
| Lab 5 | Sharded KV | **无对应** | 分片/配置变更/迁移是明确未做项，可作为下一步扩展 |

**建议**：不要重写一遍 Go Lab 才算“会 Raft”。更好的顺序是：先用本项目代码解释 Lab 3A/3B/3C/3D 的每个不变量，
再挑一个 Lab 4 的点（去重/ReadIndex）做对照，最后明确说“Lab 5 的分片/成员变更我没做”。

### 6.4 近年 Raft 改进：只挑与项目直接相关的

`面试资料/06_分布式系统与论文/近年论文_分布式存储方向/11_Raft近三年改进/` 下有 15 篇 PDF，但卡片只有 3 篇。
先读与项目直接相关的主题，不要陷入“论文清单焦虑”：

| 主题 | 代表论文（行内路径） | 与本项目的关系 |
|---|---|---|
| lease 读的正确性 | `.../11_Raft近三年改进/02_读优化与成员变更/B1_LeaseGuard_2025.pdf`、卡片 `卡片/B1_LeaseGuard.md` | 解释 `--lease-read` 的时钟假设与失效条件 |
| 本地读/读扩展 | `.../02_读优化与成员变更/B5_LAW_LocalReads_VLDB2025.pdf` | 对照 follower read / ReadIndex 的取舍 |
| 成员变更 | `.../01_协议改进/A2_Cabinet_VLDB2025.pdf`、`A3_FLEET_VLDB2025.pdf` | 明确我们没做 joint consensus 的后果 |
| 日志/存储相邻协议 | `.../03_存储与相邻协议/C1_PALF_VLDB2024.pdf`、`C2_SwiftPaxos_NSDI2024.pdf` | 对照“日志复制 + 恢复”的另一种工程解法 |
| 测试/验证 | `.../04_测试与验证/D1_ModelGuidedFuzzing_2024.pdf` | 对照 DST/突变校准的边界 |

> 引用前先核对 PDF 原文标题/年份；总索引明确提示“部分目录里 PDF 名称与卡片数量不一致”。

### 6.5 论文 → 项目的一句话结论（面试可直接用）

- **Raft 论文**：我的 ReadIndex/no-op/快照/日志压缩有理论依据；成员变更和客户端会话是缺口。
- **ARIES**：要做记录级复制，先补 index/catalog 日志、pageLSN 幂等、CLR、checkpoint 四件套。
- **Aurora**：它证明“日志是真相、页是物化”，但它是云存储架构；我借鉴分层，不照搬 quorum 实现。
- **FoundationDB**：事务日志与存储分离、自动恢复；我的命令日志只是简化版，恢复流程还差得远。
- **Calvin**：确定性复制是另一条路；我的命令级复制依赖执行确定性，所以必须先解决确定性/fence。

---

## 7. 深水题：36 问（含追问与危险答案）

> 用法：盖住“参考答法”，先自己讲 60–90 秒；讲不下去就回到对应章节/函数。
> 每题四段：**落点 / 参考答法 / 追问 / 危险答案**。危险答案是面试里最容易脱口而出、但会被一票否决的说法。
> 标记：`★` 高频；`!!` 容易被问倒；`🔴` 真实缺口，答案里必须承认。

### A. 选举、任期与安全（6 问）

#### A1 ★ 两阶段 PreVote 到底解决了什么？不这样做会怎样？

- **落点**：`StartElection` 的 PreVote 分支、`Vote` 的 `pre_vote` 分支、`prevote_test`。
- **参考答法**：没有 PreVote 时，分区恢复的旧节点会先把 `current_term_++` 再拉票；即使它日志落后、选不上，
  也会用更高 term 打断健康 leader，导致集群反复选主。现在先发 `pre_vote=true` 的预投票：不抬任期、不落盘、不记票，
  只问“如果我抬 term，你会不会投我”；拿不到多数派就保持 term 不变。拿到多数派才 `++current_term_`、落盘、正式投票。
- **追问**：正式投票阶段失败了，term 已经抬了，怎么收场？→ 退位、重置选举超时，接受“这一轮 term 已抬”的代价；
  PreVote 只减少打断，不是零成本。
- **危险答案**：“PreVote 只是性能优化，可有可无。” / “PreVote 也记票，只是不广播。”

#### A2 ★★ 投票前为什么必须先 fsync hard state？崩溃在 fsync 后、回复前会怎样？

- **落点**：`Vote` → `PersistHardStateLocked` → `HardState::Save`；`durability_test.VotePersistsTermAndVoteBeforeReply`。
- **参考答法**：顺序是“改 `voted_for_` → 落盘成功 → `granted=true`”。崩溃在 fsync 后、回复前：重启后仍记得投过谁，
  同一 candidate 再来拉票会再次 granted（幂等且安全），别人来拉票会被拒绝。如果 fsync 失败：回滚 `voted_for_` 并拒绝，
  绝不出现“投了但没记住”。否则同一任期可能投两票，选出两个 leader。
- **追问**：fsync 返回成功但磁盘缓存丢了？→ 依赖 fsync 的契约；更强需要 battery-backed cache/校验，这是硬件边界，不是协议能兜的。
- **危险答案**：“先回复再落盘，反正重启大概率还记得。” / “投票是内存操作，不需要持久化。”

#### A3 ★ 选举限制为什么比较“最后一条日志的 term 和 index”，而不是只比长度？

- **落点**：`Vote` 正式分支的日志新旧检查；`StartElection` 携带 `last_log_index/last_log_term`。
- **参考答法**：只比长度会让“日志更长但包含未提交旧任期条目”的节点当选，可能覆盖已提交条目。
  规则是：候选人的最后日志 term 更大，或 term 相同且 index ≥ 我的，才给票。这样保证新 leader 包含所有已提交条目
  （Leader Completeness 的归纳基础）。
- **追问**：日志更短但最后 term 更高的节点能当选吗？→ 可以，前提是它满足上述比较；长度不是第一关键字。
- **危险答案**：“日志越长越适合当 leader。” / “先选出来再补日志就行。”

#### A4 !! CheckQuorum 的 3× 宽限期怎么来的？`reply.success=false` 也更新 `last_ack_` 对吗？

- **落点**：`RaftLoop` 的 leader 分支、`ReplicateOnce` 的 `last_ack_[peer] = now` 位置。
- **参考答法**：宽限期取 3× 选举超时，是为了覆盖“首轮复制被死节点 RPC 超时（500 ms）拖住”的时间，避免刚当选就误退位。
  `last_ack_` 在 transport 成功、但 `reply.success=false` 时也更新，表示“对端仍接受我的 term/还能联系上”，
  这对 CheckQuorum 的**存活判断**合理；但它不是读时刻的多数派确认，不能拿来证明 ReadIndex。
- **追问**：那 Query 能不能用这个近似？→ 历史版本可以、现在不行；严格 ReadIndex 要读时刻发一轮空 AppendEntries（见 D1）。
- **危险答案**：“有 ACK 就是多数派，所以读一定线性一致。”

#### A5 ★ 随机选举超时为什么还要加 `id*47` 偏移？Windows 上双主/震荡的根因是什么？

- **落点**：`ResetElectionDeadlineLocked`；P0 踩坑记录。
- **参考答法**：纯随机在低质量随机源/同一毫秒启动时可能退化；加节点固定偏移让同时超时的概率进一步降低。
  Windows 双主/震荡的根因是 `std::random_device` 退化 + CheckQuorum 宽限期短于死节点 RPC 超时；
  修复是每节点偏移 + 宽限 3× + 选举时重置 `last_ack_`。随机化只承担 liveness，不承担 safety。
- **追问**：测试里怎么稳定复现？→ 用可控超时/假 peer/固定种子做确定性测试；不要依赖“跑很多次碰运气”。
- **危险答案**：“随机数足够随机就不会有两个 leader。” / “双主是网络问题，跟代码无关。”

#### A6 ★★ 新 leader 为什么必须提交一条 no-op 才能读？`current_term_committed_` 在哪些地方检查？

- **落点**：`StartElection` 当选分支 append 空 payload `WalEntry`；`AdvanceCommitLocked` 置位；
  `Query` 和 lease 快路径检查；`SqlCommandStateMachine::Apply` 忽略空 payload。
- **参考答法**：新 leader 的 `commit_index_` 可能还停在旧任期位置，直接当读点可能读不到“上一任期已提交但尚未在本 leader
  commit 中体现”的条目。提交一条当前任期 no-op 后，commit 才覆盖到当前任期，`current_term_committed_=true`，
  `Query` 才允许回答。no-op 是协议条目，不改变用户状态（KV 忽略空 payload，SQL 状态机第一行 return）。
- **追问**：no-op 会不会让日志多一条、影响“精确条数”测试？→ 会，测试已改为 `>=` 或允许占位；这是语义正确的代价。
- **危险答案**：“no-op 没有意义，删掉也能读。” / “no-op 会写一个空 key 进状态机。”

### B. 日志复制与提交（7 问）

#### B1 ★★ fsync-before-ACK 的精确顺序在哪几个函数？中间失败会怎样？

- **落点**：`ReplicaServer::Apply` 第 6–9 步、`Propose` 第 3–6 步；`WalWriter::AppendBatch`；`durability_test`。
- **参考答法**：follower：锁内改内存日志/记冲突 → 锁外 `RewindTo` + `AppendBatch`（内部 fsync）→ 成功后才锁内推进
  `persisted_index_`/`commit` → 锁外 `ApplyCommitted` → `reply.success=true`。任何落盘失败都 `persist_errors_++`、
  `success=false`，leader 会重发。leader：先 `wal_writer_->Append` fsync 成功，才进入多数派等待；失败绝不回成功。
- **追问**：锁外 fsync 期间又收到 AppendEntries 怎么办？→ `apply_latch_` 串行整条 Apply；含截断的批次在 `WalWriter` 内部也按序串行。
- **危险答案**：“先 ACK 再异步刷盘，吞吐更高。” / “fsync 失败下次再补就行。”

#### B2 ★★ 为什么 commit 只能提交当前任期的条目？构造 Figure 8 反例。

- **落点**：`AdvanceCommitLocked` 的 `TermAt(index)==current_term_`；`MajorityIndexLocked`。
- **参考答法**：反例：旧 leader 把旧任期条目复制到多数派但未提交就崩溃；新 leader 可能没有这条。若“多数派有”就提交，
  之后新 leader 又可能用自己的条目覆盖它，已提交条目被覆盖。只提交当前任期条目，把“旧任期是否提交”交给当前任期的新条目顺带推进。
- **追问**：新 leader 一直不写新数据，旧尾部的 commit 怎么推进？→ 不会推进；这正是 leader no-op 要解决的（A6）。
- **危险答案**：“多数派 match 就可以 commit，Raft 没那么讲究。” / “旧任期条目永远不能提交。”

#### B3 ★ 快速回退的三种分支分别处理什么？`x_term/x_index/x_len` 谁填的？

- **落点**：`Apply` 的拒绝分支填 `x_term/x_index/x_len`；`ReplicateOnce` 的应用回复分支。
- **参考答法**：`x_len>0 && x_term==0`：follower 日志太短，`next=x_len`；`x_term!=0`：follower 在 `prev` 位置有冲突 term，
  leader 找该 term 的最后一条 +1（找不到用 `x_index`）；其他失败：`next-1` 兜底。这样避免每次只退一条。
- **追问**：`x_index` 落在 leader 已压缩的 base 之前怎么办？→ `next` 可能 ≤ base，下一轮改走快照（B5）。
- **危险答案**：“失败就 next-- 一条条试，总能追上。”

#### B4 ★ 为什么 AppendEntries 要分批？不分批的实际 bug 是什么？

- **落点**：`FillAppendEntries`（单窗 ≤ `kMaxEntriesPerRequest=4096`、8 MiB − 256 KiB 预算）；`append_batch_test`。
- **参考答法**：一帧有 `kMaxBodyBytes=8 MiB` 上限；backlog 超过 4096 条或 payload 太大时，不分批会组出超限帧，
  对端拒帧/断连，复制停滞。修复后每轮只发一个窗口，follower 追平后下一轮继续。
- **追问**：每轮只发一窗会不会饿死其他 peer？→ 这是吞吐/公平性取舍；当前实现是每轮对各 peer 各发一窗，慢 peer 可能拖一轮（U9）。
- **危险答案**：“AppendEntries 一次能带多少带多少，反正 TCP 会分片。”

#### B5 !! `next_index` 与 `log_.BaseIndex()` 的交互：什么时候必须发快照而不是 AppendEntries？

- **落点**：`ReplicateOnce` 的 `need_snapshot` 判断；`SendSnapshotToPeer`；`Apply` 的 `prev_term = TermAt(next-1)`。
- **参考答法**：leader 压缩后 `base>0`，若 `next_index_[peer] <= base`，普通 AppendEntries 组不出来（`prev_term` 对
  `next-1 < base` 返回 0，follower 会拒绝），必须发 `InstallSnapshotChunk`。follower 的 `x_index` 也可能落在 base 之前，
  同样把 next 推到 base 之下触发快照。
- **追问**：没挂 `snapshot_store_` 会怎样？→ next 卡在 base 之下，AppendEntries 永远被拒；这是配置错误，daemon 要求快照与分段 WAL 一起用。
- **危险答案**：“日志压缩后 leader 仍能用 AppendEntries 补齐。” / “follower 太短就逐条减 next，总会追上。”

#### B6 ★★ 组提交到底合并了什么？`WalLog` 怎么做到整批 fsync？

- **落点**：`WalWriter::Loop` 的合并批次；`WalFile::AppendBatch` 一次 fsync；`WalLog::AppendBatch` 整批 buffer、段内一次 fsync。
- **参考答法**：`WalWriter` 把 0.5 ms 窗口内多个任务合并成一批，`WalFile` 路径一批一次 write+fsync（实测 200 次 append → 25 次 fsync）。
  默认分段路径 `WalLog::AppendBatch` 也改成整批拼 buffer：段内一次 `fwrite+fflush+fsync`，跨段每段一次；
  组提交收益在分段路径生效。fsync 之前不 ACK 的语义没变。
- **追问**：200→25 的数字还能用吗？→ 它是 `WalFile` 路径的历史实测；`WalLog` 现在看“批次数 + 段数”，不是记录数。
- **危险答案**：“跨段也只付一次 fsync。” / “组提交等于全局只有一次 fsync。”

#### B7 ★ `FlushCommitted` 重复写盘的根因是什么？为什么 compaction 测试偶发“剩 2 条”？

- **落点**：`ReplicatedWal::FlushCommitted` 的两个调用点（Append 主路径 + 复制 worker）；`wal_flush_mutex_`。
- **参考答法**：两个线程都在锁外计算“已提交未落盘”区间，然后各自写同一批记录，导致 WAL 里多出重复条目；
  compaction 测试偶发“剩 2 条”曾被误判为 Windows 抖动。修法是用 `wal_flush_mutex_` 把“算区间 → 写盘 → 推进
  `persisted_index_`”整体串行。根因不是磁盘，是并发区间计算。
- **追问**：`wal_flush_mutex_` 和 `WalWriter::io_mutex_` 什么关系？→ 前者串行化“提交前缀刷盘”这段逻辑，后者串行化真正文件写；
  两者保护对象不同，不要合并成一个“大锁”。
- **危险答案**：“偶发失败是 Windows 文件系统抖动，重跑就好。”

### C. 持久化、恢复与快照（7 问）

#### C1 ★★ 四个下标（`commit_index`/`last_applied`/`snapshot_index`/`wal base`）的关系？为什么 commit 不持久化？

- **落点**：`RecoverFromWal`、`TakeSnapshot`、`WalFile`/`WalLog` 的 base；`ApplyCommitted`。
- **参考答法**：`wal_base ≤ snapshot_index`（否则拒启）、`last_applied ≤ commit_index`。恢复时状态机 = 快照点 S，
  日志 = S+1..N，`commit=last_applied=base=S`；尾部可能已提交也可能没有，不能直接 Apply，要等 leader 的 `leader_commit` 推进。
  `commit_index` 不持久化是安全的：它由复制重新达成；持久化反而可能把“未真正提交”的点带回来。
- **追问**：崩溃前状态机已 Apply 到 C>S，重启会重复吗？→ 从快照 S 重放，不是从内存继续；只要 Apply 确定性/幂等，结果一致。
- **危险答案**：“commit 不落盘就会丢已提交数据。”

#### C2 ★ WAL 记录头为什么 24 字节？CRC 覆盖哪些字节？遇到 CRC 错为什么截断而不是跳过？

- **落点**：`wal_record.h` 的 `EncodeRecord/DecodeRecord`；`WalFile::Recover` / `WalLog::ScanSegmentFile`。
- **参考答法**：头是 `magic/version/reserved/term/lsn/len`，加 payload 后 CRC32 覆盖 header+payload；24 B 是固定布局、便于顺序扫描。
  CRC 错说明这条记录可能只写了一半（torn tail）或损坏；恢复时截断到它之前，保证日志停在完整记录边界。
  跳过会留下一个“无法解释的洞”，后续记录的下标/长度都对不上。
- **追问**：CRC 能防什么、不能防什么？→ 能防半条记录/传输损坏；不能防“CRC 也正确的静默损坏”，也不能防整条记录丢失。
- **危险答案**：“CRC 能防所有磁盘损坏。” / “CRC 错就跳过这条，后面的还能用。”

#### C3 !! 分段 WAL 恢复：为什么只有最后一段允许截断，中间段坏必须拒启？

- **落点**：`WalLog::ScanDirectory` / `ScanSegmentFile(allow_truncate = is_last)`；`wal_log_test`。
- **参考答法**：最后一段的尾部可能是崩溃时写了一半，截断它等价于“这条没提交”；但中间段坏意味着它后面的段无法与
  “段名起始下标 + 段内顺序”对上，强启会把日志拼错，宁可拒绝启动让人工恢复。
- **追问**：`CURRENT`/manifest 写一半崩溃怎么办？→ 恢复以目录扫描为准，`CURRENT` 只提供 `base_index`；
  配合“快照 index ≥ WAL base”的守卫，manifest 半写不会悄悄丢段。
- **危险答案**：“中间段坏就跳过，反正有快照。” / “manifest 是真相，目录扫描不可靠。”

#### C4 ★ `SnapshotStore::Save` 的原子发布步骤？为什么最新一代坏了不退回旧代？

- **落点**：`SnapshotStore::Save`、`ReadGeneration`、`Load`、`CleanupBroken`；`snapshot_state_test`。
- **参考答法**：`tmp 目录 → state.bin fsync → MANIFEST fsync → fsync(tmp) → rename → fsync(父目录) → 清理旧代`。
  加载只认最新一代，逐项校验目录名/index/长度/CRC；最新一代坏就报错，因为退回旧代意味着状态机回退到更旧状态，
  可能把已 apply 的数据“忘掉”。保留 2 代是给“发布新一代后、旧代还没删”留窗口，不是给加载回退用。
- **追问**：rename 是原子的，那还需要 fsync 父目录吗？→ 需要；rename 的目录项持久化要 fsync 父目录，否则掉电后可能看不到新名字。
- **危险答案**：“有 tmp+rename 就不会有半代快照。” / “最新代坏了就用上一代，反正更安全。”

#### C5 ★★ `TakeSnapshot` 为什么必须“先写快照、再压缩内存日志、最后删 WAL”？

- **落点**：`TakeSnapshot` 的调用顺序；`CompactWal`；`fault_injection_test`。
- **参考答法**：快照落盘成功后，压缩后的前缀才有另一个持久副本；如果先删 WAL 再拍快照，中间崩溃就永久丢掉这段前缀。
  先 `SnapshotStore::Save` → 更新 `snapshot_index_` → `log_.CompactTo(up_to)`（内存前缀）→ `CompactWal(up_to)`（删段）。
  `log_.CompactTo` 不能省，否则 leader 的 `next_index` 永远大于 `BaseIndex`，不会触发快照安装。
- **追问**：TakeSnapshot 和 ApplyCommitted 怎么互斥？→ `state_machine_latch_` 同时保护“取条目+Apply+推进 last_applied”和 Serialize。
- **危险答案**：“先删 WAL 再拍快照可以省磁盘峰值。” / “快照失败就下次再拍，先 GC 没关系。”

#### C6 !! 分块 InstallSnapshot 的三个阶段？安装期间 AppendEntries 还能处理吗？

- **落点**：`InstallSnapshotChunk` 阶段 1/2/3；`snapshot_stage_latch_`、`apply_latch_`、`state_machine_latch_`。
- **参考答法**：阶段 1 校验（term/幂等/范围/CRC）；阶段 2 暂存 `.part`（offset 不连续回 `next_offset`）；阶段 3 收尾
  （Save → 幂等复查 → Restore → 换日志/WAL）。安装期间普通 AppendEntries 仍可处理（只有暂存锁），
  收尾用 `apply_latch_` 串行；如果安装期间 follower 被正常复制追上，收尾复查 `last_index <= LastIndex()` 后幂等结束。
- **追问**：两个 leader 交替发快照会不会装错代？→ term 检查拒绝旧 leader；同 term 不可能有两个合法 leader；
  旧 `last_index` 的块晚到会被幂等检查挡住。但“幂等”不等于“并发随便装”，仍靠锁串行。
- **危险答案**：“快照安装是幂等的，所以可以并发随便装。”

#### C7 🔴 恢复时 `snapshot_index < WAL base` 为什么拒绝启动？新节点从空目录怎么追？

- **落点**：`RecoverFromWal` 的 guard；`SendSnapshotToPeer` / `InstallSnapshotChunk`。
- **参考答法**：`snapshot_index < WAL base` 说明 WAL 中段已经被 GC，而快照比它旧——中间那截日志没了，
  按这种状态恢复出来的状态机一定是错的，宁可拒绝启动。新节点从空目录加入：leader 发现 `next_index <= BaseIndex`，
  先 `TakeSnapshot`（没有就现打一份），再 64 KiB 分块安装；follower 收满后 Save/Restore/换日志，再继续追尾日志。
- **追问**：如果快照与 WAL base 相等呢？→ 合法，恢复从 base 开始；恢复后 `commit=last_applied=base`。
- **危险答案**：“尽量恢复总比拒启好。” / “新节点直接从第一条日志开始追就行。”

### D. 读一致性、lease 与线性化（6 问）

#### D1 ★★ 旧 ReadIndex 的缺口是什么？严格 ReadIndex 具体怎么确认“读时刻我仍是 leader”？

- **落点**：`ReplicaServer::Query`；`multi_node_test.ReadIndexRejectsStaleLeaderAfterPartition`；`cluster_faults_test`。
- **参考答法**：旧实现用“最近 2×election_timeout 内有 ACK 的 peer 数 ≥ quorum”近似，分区旧 leader 在窗口内仍可能返回旧值。
  严格实现：锁内取 term/read_index/last_index/last_term；锁外向每个 peer 发一轮空 AppendEntries（当前 term）；
  统计同 term 回复达到 quorum 才算读时刻 leader；任何更高 term 立即退位并失败；然后重新确认 role/term 未变、
  取最新 commit 作为读点，等 `last_applied ≥ read_index`，最后在状态机锁下读。
- **追问**：为什么读点取“重新确认后的最新 commit”而不是开始时的？→ 确认期间可能有新的提交；用最新值避免读点落后。
- **危险答案**：“leader 内存读就是线性一致，不需要心跳确认。”

#### D2 ★★ lease 读的安全条件是什么？为什么默认关闭？

- **落点**：`SetLeaseReadEnabled/SetLeaseDurationMs/SetMaxClockDriftMs`、`LeaseValid`、`ReplicateOnce` 续约、
  `replicationd` 启动校验。
- **参考答法**：条件 `lease_duration + max_clock_drift + RTT_margin < election_timeout`（默认 150+20+20 < 300），
  保证旧 leader 的 lease 到期前，新 leader 不可能选出并完成一次写。lease 有效且 `current_term_committed_` 时可本地读，
  否则回退严格 ReadIndex。默认关闭，因为依赖有界时钟漂移；没有 NTP/不能接受假设时，正确性优先。
- **追问**：NTP 同步了就一定安全吗？→ 不；还要考虑时钟跳变、RTT 抖动、租约续约边界；条件不满足就不能开。
- **危险答案**：“lease 永远不会错，只要机器时间差不多。” / “lease 就是 ReadIndex 的别名。”

#### D3 ★ leader no-op 和 ReadIndex 是什么关系？no-op 会不会污染用户状态？

- **落点**：`StartElection` no-op、`AdvanceCommitLocked`、`Query` 的 `current_term_committed_`、`StateMachine::Apply`。
- **参考答法**：no-op 让 `commit_index` 覆盖到当前任期，`current_term_committed_` 变 true，ReadIndex 才有合法读点；
  没有 no-op 时，新 leader 可能用滞后的 commit 读。no-op 是空 payload：KV 忽略，SQL 状态机第一行 return，
  不会写用户 key/表，但会占一个日志 index（测试里对精确条数的断言要放宽）。
- **追问**：no-op 除了推进 commit 还有什么用？→ 顺便确认新 leader 的复制能力（能提交一条当前任期条目）。
- **危险答案**：“no-op 是空操作，不用进日志/不用提交。” / “no-op 会多写一个空 key。”

#### D4 ★★ 线性一致性检查器怎么判？为什么“通过一段历史”不等于“证明线性一致”？

- **落点**：`src/include/replication/linearizability.h`、`tools/lincheck`、`linearizability_test`、`cluster_faults_test`、`tools/chaos-client`。
- **参考答法**：DFS 在“未线性化的操作”里选候选：候选必须 `start <= min(end of 未线性化)`（不违背实时顺序）；
  读操作的值必须等于当前值；写操作更新当前值；用 `(mask, value)` 记忆化；上限 256 个操作（4 个 `uint64_t` 的位掩码）。
  新增 `Status{kOk,kFailed,kUnknown}`：failed 跳过、未知读无观察值、未知写按“生效/不生效”双分支；unknown 写可能已提交也可能没提交。
  通过只说明**这段历史**存在一个线性化顺序，不证明所有可能历史都满足；要靠多轮随机历史、真实分区、DST、模型/不变量提高置信度。
- **追问**：检查器上限 256 ops 有什么影响？→ 超过 256 的长历史仍需分段或换 Porcupine 类实现；当前 `chaos-client` 的 2 写 2 读、100 ops 历史可完整判定；真实 e2e 的 unknown 写尚未造出（CheckQuorum 下旧 leader 多返回明确 `not_leader`），unknown 语义由单测/CLI 校准覆盖。
- **危险答案**：“检查器过了就是线性一致，已经证明。”

#### D5 🔴 follower read 的 `read_index/min_apply_index/not_ready` 各解决什么？默认 SQL 读现在走什么？

- **落点**：`SqlRequest.request_read_index/min_apply_index`、SQL handler 只读分支、`bustub-sql-client --read-follower`。
- **参考答法**：`request_read_index` 让 leader 走严格 ReadIndex 返回读点；`min_apply_index` 让 follower 等到
  `last_applied ≥ 读点` 再执行，避免读旧值；追不上返回 `not_ready`。**Step 1 之后默认 SELECT 也走 leader ReadIndex**；
  follower 默认读返回 `NOT_LEADER`，只有 `--stale-read` 才本地旧读。
- **追问**：那默认读能保证什么？→ leader 上读点由严格 ReadIndex 确认，执行前再校验 role/term；但 follower 的默认读
  不会自己变新鲜，事务读还要等 Step 2 的 read_ts 绑定。
- **危险答案**：“任意副本读都线性一致。” / “follower read 永远不会返回旧值。”

#### D6 ★ 分区后的旧 leader 为什么读失败而不是返回旧值？fail-closed 的代价是什么？

- **落点**：`Query` 的 acks/quorum 检查、`reply.term` 更高时退位。
- **参考答法**：旧 leader 无法在读时刻拿到多数派确认，就不能证明自己仍是 term T 的 leader；返回旧值会违反线性一致。
  所以 fail closed：宁可读失败，让客户端重试/找新 leader。代价是分区期间读可用性下降（少数派侧不可读），
  换来的是不返回错误数据。若业务需要可用性，应显式选择 stale/最终一致读（当前 SQL 层没有正式 stale 读 API）。
- **追问**：客户端怎么恢复？→ 失败回包带 leader 提示/客户端轮询 `--leader`；恢复后新 leader 读已提交值。
- **危险答案**：“旧 leader 继续读，等恢复后再合并/修复。”

### E. SQL 复制、事务与 fence（6 问）

#### E1 ★★ 命令级复制和 WAL 记录级复制的边界在哪？为什么 MVP 选命令级？代价是什么？

- **落点**：`SqlCommandStateMachine`；`SQL复制MVP实现说明.md` §2；架构设计的三条路线。
- **参考答法**：命令级复制 SQL 文本，要求各副本执行结果确定；WAL 记录级复制存储操作/日志记录，要求完整 index/catalog 日志和
  确定性页/RID 分配。MVP 选命令级是因为 BusTub `LogRecovery` 主要 redo table heap、索引页没有完整 WAL，
  follower 只 replay WAL 会索引不一致；命令级让执行器自己维护索引，最快打通端到端。代价是依赖执行确定性、
  失败只能 fence；物理快照已落地，但大库流式仍待补。
- **追问**：怎么证明执行确定性？→ 差分测试/固定种子/禁用并行与时间依赖；当前没有系统化证明，这是缺口。
- **危险答案**：“命令级和记录级等价，反正都复制 SQL。” / “命令级已经解决了索引一致性。”

#### E2 ★★ commit 之后执行失败为什么 fence，而不是 undo？

- **落点**：`ExecuteLeaderSql` 失败分支、`kFence` 日志、`FenceLocked`、`/readyz`、`rebuild_sql_replica.sh`。
- **参考答法**：命令级复制没有可靠的 undo（执行器已经改了表/索引/BufferPool，回滚需要完整 undo 日志，而当前没有）；
  如果 leader 失败、follower 成功，就会静默分歧。所以保守处理：fence 当前节点、把 `kFence` 写进 Raft 让 follower 也停，
  等人工从快照/重建恢复。这是“防止静默分歧”，不是“自动修复”。
- **追问**：fence 重启后还在吗？→ 构造函数检测 FENCE 文件，重启保持；`Restore()`（启动恢复/InstallSnapshot）
  也**不会**清 fence；只有显式 `Reset()`/重建才清。当前没有生产级自动摘除 controller，只有脚本/单机 watcher。
- **危险答案**：“fence 后自动回滚/自动恢复就行。” / “fence 只是日志级别的问题。”

#### E3 ★ request_id 去重怎么保证“重试不重复写”？为什么去重结果必须进快照？

- **落点**：`dedup_`（`ClientDedup{max_seq, watermark, recent}`）、`DedupHitLocked`、`RecordDedupResultLocked`、`GcDedupLocked`、`Serialize/Restore`。
- **参考答法**：幂等键是 `(client_id, request_id)`；leader 执行前查该 client 的窗口——`recent` 命中回缓存，`<= watermark` 只回成功空输出（绝不重执行）；
  follower `Apply` 同样跳过；快照 SQP6 把窗口一起持久化，装快照后重试仍安全。
  GC 只在区间连续时推进 watermark，各副本按同一日志得到同一结果；窗口外重试是“已执行但输出不可用”，不是重复执行。
- **追问**：为什么不用 Raft index 做去重键？→ index 在重试/切主后会变；客户端请求身份必须独立于日志位置。
- **危险答案**：“客户端重试天然幂等，不需要去重表。” / “去重表放内存就行，重启丢了也无所谓。”

#### E4 🔴 多语句事务现在做到哪一步？切主时会怎样？

- **落点**：`BusTubInstance::EnableManagedTxn`、`CurrentTxnId`、`SqlRequest.txn_id`、`TXN_MISMATCH`、`AbortOpenTxn`。
- **参考答法**：同一交互式会话里 BEGIN/DML/COMMIT 作为独立 Raft 日志按序执行，follower 按相同顺序执行，
  事务状态由 BusTub 维护；客户端用 `txn_id` 绑定，server 校验不一致返回 `TXN_MISMATCH`。
  **已做**：client/txn session、txn_id 绑定/校验、promotion abort、completed 状态进快照、txn_status 查询、COMMIT 重试幂等；
  **没做**：active session 进快照、status TTL/GC。
- **追问**：切主后未提交事务会怎样？→ 新 leader 的 promotion monitor 会追加 `ABORT;`，但客户端拿不到“已提交/已回滚/未知”三态，
  需要重建会话/重试；完整 session/abort 方案仍是下一步。
- **危险答案**：“已经支持完整分布式事务。” / “BEGIN/COMMIT 复制了就自动两阶段提交。”

#### E5 ★ 物理快照和逻辑 SQL dump 差在哪？大库会怎样？

- **落点**：`BuildSqlDumpLocked`、`Serialize/Restore`；[七个缺口-具体解决方案.md](../七个缺口-具体解决方案.md) §4 的物理 checkpoint 方案。
- **参考答法**：逻辑 dump 生成 `CREATE TABLE/INSERT/CREATE INDEX` + 去重表，恢复时重建 BusTub 再逐条执行；
  物理 checkpoint 直接复制页/文件/catalog/MANIFEST。逻辑 dump 实现简单、跨版本友好，但大库慢、占内存、
  不是页级一致；有活动事务时直接拒绝拍快照。物理 checkpoint 才能做到快速恢复/流式安装。
- **追问**：为什么不能直接用 BusTub 现成 checkpoint？→ 课程主路径没有完整整库 checkpoint；索引/catalog/事务状态的
  原子发布也要额外设计，所以是方案。
- **危险答案**：“逻辑 dump 就是 checkpoint。” / “大库只是慢一点，不会 OOM。”

#### E6 !! `bustub-replica` 重启后 SQL 状态从哪来？为什么不能把 `.db` 文件当持久化真相？

- **落点**：`SqlCommandStateMachine` 构造函数、`RecreateDbLocked`、`RecoverFromWal`、`SnapshotStore::Load`。
- **参考答法**：构造函数会 `RecreateDbLocked()`：删除并按 `db_path` 新建空 BusTub；随后 `RecoverFromWal` 先加载 v2 快照
  `Restore`，再把 WAL 尾部作为日志恢复，后续由 leader 的 commit 推进 apply。也就是说持久化真相是 **Raft 日志 + 快照**，
  不是那个 `.db` 文件。没有快照时要全量重放；要 GC WAL 必须先有快照。
- **追问**：那 `.db` 文件还有什么用？→ 运行期 BusTub 的存储文件；重启后会被重建/覆盖，不是恢复入口。
- **危险答案**：“重启会加载 `.db` 文件，所以数据一直在。” / “快照可有可无，日志全量重放就行。”（没有快照时 WAL 不能 GC，重启会越来越慢）

### F. 验证、数字与边界（4 问）

#### F1 ★★ DST 的“突变校准”是什么？为什么测试通过还需要证明测试能抓到错？

- **落点**：`test/recovery/dst_sim.h`、`dst_test.cpp`；`SetCommitAnything(true)`。
- **参考答法**：把“只能提交当前任期”这个条件故意关掉（模拟一个真实 bug），DST 必须在 80 个种子内报出违规；
  如果抓不到，说明不变量/故障组合太弱，测试通过也没有意义。这是“测试的测试”（mutation testing 思想）。
  DST 边界：它是协议模型（单线程事件队列/虚拟时钟/网络/磁盘），不是 `ReplicaServer` 本身；不覆盖快照/PreVote/CheckQuorum/真实 socket。
- **追问**：DST 抓不到哪些 bug？→ 线程/锁 bug、真实 socket 半死连接、文件系统语义、快照安装并发、性能问题。
- **危险答案**：“DST 过了就不用真集群测试。” / “DST 测的就是生产代码。”

#### F2 ★ `crash_matrix_test` 用 fork + `_Exit(9)` 模拟掉电，和真实掉电差什么？为什么还值得做？

- **落点**：`FaultyWalStorage` 的 `crash_before_append_at/crash_after_append_at`；`crash_matrix_test`。
- **参考答法**：`_Exit` 跳过析构/flush，能精确控制“fsync 前/后”的崩溃点，验证“fsync 前只丢正在写的那条、fsync 后一条不少”；
  但它不模拟页缓存丢电、扇区撕裂、文件系统 journal 恢复，也不是真实断电。值得做是因为它把**顺序语义**变成可重复断言，
  真实掉电测试成本高且不可控；两者互补。
- **追问**：那怎么补真实掉电？→ 需要可控块设备/虚拟机掉电、fsck、ENOSPC/EIO 注入；当前明确未做。
- **危险答案**：“fork 测试等价于真实断电。” / “跑过 crash matrix 就不会丢数据。”

#### F3 ★★ soak 收尾为什么要补 drain 提案？commit 停在 acked 之前是不是丢数据？

- **落点**：`verify_p5.sh` 的 drain；`AdvanceCommitLocked` 的当前任期规则。
- **参考答法**：kill 过 leader 后，新 leader 需要提交一条**当前任期**的新记录，才能把旧任期尾部一起带进 commit（Raft §5.4.2）。
  所以 soak 收尾要补 drain 提案，让 commit 水位追平；否则 commit 会停在 acked 之前——这是协议语义，不是丢数据。
  判断是否丢数据要看“重启后已提交记录是否仍在”，不是看 soak 结束瞬间的 commit 是否等于 ACK 数。
- **追问**：如果新 leader 一直没写新记录呢？→ commit 不前进，读点也不前进；no-op 在真实运行时会补这一条。
- **危险答案**：“commit 落后于 ACK 就是 bug。” / “drain 是测试作弊。”

#### F4 🔴 58 target / 559 例、84.7%、TSan 0 races 各自的测量条件？哪些结论不能从这些数字推出来？

- **落点**：`scripts/linux/ci.sh`、覆盖率报告、[interview/项目完成版-面试问题清单.md](../interview/项目完成版-面试问题清单.md) §0。
- **参考答法**：559 是默认 gtest 用例数（553 PASS + 6 SKIP；原 552 + 新增 7 个 linearizability；legacy 8 target / 35 例另 job）；Windows 上 POSIX-only 为空跑；84.7% 只统计 `src/replication` 行覆盖（7890/9317，门禁 ≥83.7%），`src/bustub_replica` 不计入；TSan 0 races 是当前 58 target 矩阵的观测结果。
  不能推出“没有未知 bug”“SQL 复制也覆盖 84.7%”“所有平台都 559”“线性一致已证明”。
- **追问**：为什么和旧文档的 143/79.0% 不一样？→ 那是 2026-11-25 的历史口径；当前默认矩阵是 58 target / 559 例，覆盖率 84.7%；历史数字只能用于对比。
- **危险答案**：“58 target 全绿说明系统没 bug。” / “TSan 0 就代表线程安全。”

---

## 8. 4 周学习/实验路线 + 自测清单

> 前提：每天 2.5–3 小时，周末可加半天。目标不是“看完”，而是四周后能**画三条链、跑三类实验、说清四种边界**。
> Windows 上能完成阅读、单测子集和 SQL 单节点；集群/POSIX 用例用 Linux 或 WSL。

### 8.1 四周安排

| 周 | 目标 | 读 | 做（实验/产出） | 验收 |
|---|---|---|---|---|
| **W1** | 跑起来 + 建立地图 | [README](../README.md)、[全项目代码阅读顺序-BusTub核心+复制层.md](../全项目代码阅读顺序-BusTub核心+复制层.md) §0–2、[bustub-replication-p0-p5-guide-zh.md](../bustub-replication-p0-p5-guide-zh.md) §1–3；Raft 论文图 2/§5.4.2 | 构建；跑 `run_demo.sh`；跑 `wal_log_test`/`durability_test`；手画“Propose→fsync→多数派→apply”和“选举→no-op”两张图 | 能不看文档讲 3 分钟写链；能指出每一步失败会怎样 |
| **W2** | Raft 核心 + 故障 | [时序图-Raft操作代码级.md](../时序图-Raft操作代码级.md) 1–7、10–13；`tcp_transport.cpp` 的 Apply/Propose/Vote/StartElection/ReplicateOnce/AdvanceCommitLocked；`durability_test`/`prevote_test`/`log_replication_test` | kill leader/重启；用 `showcase --scenario` 做分区/恢复；跑 `verify_p4.sh`；记录每次重选时间与日志 | 能解释快速回退三分支、只提交当前任期、PreVote 两阶段；能复述一次 kill -9 的日志时间线 |
| **W3** | 快照 + 读一致性 + SQL MVP | [SQL复制MVP实现说明.md](../SQL复制MVP实现说明.md)、[目标B短周期落地-在线备份-认证-ReadIndex.md](../目标B短周期落地-在线备份-认证-ReadIndex.md)、`snapshot_store.*`、`chunked_snapshot_test` | 跑 `verify_backup.sh`；3 节点 SQL demo + kill leader；`--read-follower` 读；触发 fence（插错类型）观察 readyz 503；跑 `chunked_snapshot_test` | 能画安装三阶段；能说清 ReadIndex/lease/no-op 的关系；能区分 SQL 三种读法 |
| **W4** | 缺口 + 论文 + 面试 | [七个缺口-具体解决方案.md](../七个缺口-具体解决方案.md)、[架构设计-BusTub与复制层融合方案.md](../架构设计-BusTub与复制层融合方案.md)、5 篇论文卡片（§6.1）、[interview/项目完成版-面试问题清单.md](../interview/项目完成版-面试问题清单.md) | 写 1 页“物理 checkpoint 或 StorageLogRecord 方案”；把 §5.9 状态表默写一遍；用 §7 抽 10 题做模拟面试；准备 30 秒/3 分钟口播 | 能明确说“已实现/部分/方案/不能声称”；任何数字都能带条件；被追问时不改口 |

### 8.2 每日节奏（建议）

```text
30 min  复习昨天：不看资料复述一个机制/一条链
90 min  读代码/论文：只追一条链，不做“全文件通读”
30 min  实验：改一个参数/杀一个进程/看一个指标，记录输入与输出
30 min  写笔记：3 条“我确认的事实” + 1 条“我还不确定的问题”
```

笔记模板（每条机制都按这个写）：

```text
机制：
代码入口：
前置条件：
失败分支：
测试/证据：
我能说 / 我不能说：
```

### 8.3 实验清单（命令按你的构建目录替换）

```bash
# 1) 构建（Linux 示例）
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j"$(nproc)" --target replicationd raftctl replication-demo \
  wal_log_test snapshot_state_test chunked_snapshot_test

# 2) 复制层单测过滤集（具体过滤器以 ctest -N 输出为准）
ctest --test-dir build-linux -R 'WalLogTest|SnapshotStateTest|ChunkedSnapshotTest|DstTest|DurabilityTest|PreVoteTest'

# 3) 多进程 demo（分段 WAL + v2 快照）
DATA_DIR=/tmp/demo bash scripts/linux/run_demo.sh 18301

# 4) P4 部署/运维演练（SIGTERM/kill -9/滚动重启/备份恢复）
bash scripts/linux/verify_p4.sh 21000

# 5) P5 故障注入 + soak（20 s）
SOAK_SECONDS=20 bash scripts/linux/verify_p5.sh 24100

# 6) 在线快照备份/恢复闭环
bash scripts/linux/verify_backup.sh

# 7) 展示剧本（3 节点；有浏览器可看控制台）
bash scripts/linux/showcase.sh
```

SQL 复制 MVP（3 节点示例）：

```bash
# 每节点一个进程；端口/目录按机器调整
build-linux-debug/bin/bustub-replica --id 0 --port 27300 \
  --peers 27300,27301,27302 \
  --db artifacts/sql/node0/bustub.db \
  --raft-data artifacts/sql/node0/raft \
  --snapshot-dir artifacts/sql/node0/snap \
  --hard-state artifacts/sql/node0/hs.bin \
  --wait-ms 3000 --serve

# 交互式客户端（事务必须同会话）
build-linux-debug/bin/bustub-sql-client --ports 27300,27301,27302
#   CREATE TABLE t(id INT, v INT);
#   BEGIN; INSERT INTO t VALUES (1,10); COMMIT;
#   SELECT * FROM t;

# 在线快照（备份 MVP）
build-linux-debug/bin/raftctl --port 27300 --port 27301 --port 27302 --snapshot
```

观察点（每次实验至少记录 3 个）：

1. `/metrics` 的 `raft_term/raft_role/raft_commit_index/raft_last_applied/wal_fsync_total`；
2. `raftctl --status` 的 `role/leader/term/log/commit`；
3. 进程日志里的 `election_start/election_win/step_down/snapshot_install_done/persist_fail`；
4. `/readyz` 在 fence/无 leader 时的状态码。

### 8.4 自测清单（34 项，能全部打勾再上考场）

#### A. 代码定位（8 项）

- [ ] 能指出 `ReplicaServer::Propose` 中“fsync 成功才继续”的那一行/那个分支。
- [ ] 能指出 follower `Apply` 中“先落盘再 ACK”的顺序（哪一步改 `persisted_index_`、哪一步回 success）。
- [ ] 能指出 `Vote` 中“落盘成功才 granted”的顺序，以及失败时怎么回滚 `voted_for_`。
- [ ] 能指出 `AdvanceCommitLocked` 里“只提交当前任期”的条件，并说出 `MajorityIndexLocked` 怎么取中位数。
- [ ] 能指出快速回退三种分支对应的回复字段（`x_len/x_term/x_index`）。
- [ ] 能指出 `TakeSnapshot` 的“Serialize → Save → CompactTo → CompactWal”顺序。
- [ ] 能指出 `InstallSnapshotChunk` 三阶段各自持哪把锁。
- [ ] 能指出 SQL handler 的写路径、默认读路径、`request_read_index` 路径分别是哪几行分支。

#### B. 机制解释（8 项）

- [ ] 能解释 PreVote 为什么“不抬任期/不落盘/不记票”，以及失败后 term 为什么不变。
- [ ] 能解释 CheckQuorum 的 3× 宽限期和 `last_ack_` 更新规则。
- [ ] 能画 Figure 8 反例，解释“只提交当前任期”。
- [ ] 能解释 leader no-op 与 `current_term_committed_`、ReadIndex 的关系。
- [ ] 能解释 WAL 24 B 头/CRC/恢复截断点的关系。
- [ ] 能解释分段 WAL 为什么“只有最后一段允许截断”。
- [ ] 能解释 v2 快照的原子发布和“最新代坏了不退回旧代”。
- [ ] 能解释严格 ReadIndex 与 lease 的区别、lease 的安全条件。

#### C. 实验证据（7 项）

- [ ] 跑过 `durability_test`，能说出它钉住的两个崩溃语义。
- [ ] 跑过 `prevote_test`，能说出两个用例分别断言什么。
- [ ] 跑过 `chunked_snapshot_test`，能说出乱序续传/坏块/幂等各怎么测。
- [ ] 跑过 `verify_p4.sh`，能复述 SIGTERM 停机顺序与 exit 0 的原因。
- [ ] 跑过 `verify_p5.sh`，能解释 soak 收尾为什么补 drain。
- [ ] 跑过 `verify_backup.sh`，能说出 RPO 边界（备份后续写不包含）。
- [ ] 跑过 SQL 3 节点 + kill leader，能说出 leader hint/重试/去重如何配合。

#### D. 边界与口径（7 项）

- [ ] 能主动说出“SQL 复制是命令级，不是 WAL 记录级”。
- [ ] 能主动说出“没有成员变更、mTLS、PITR；token 不是 mTLS”。
- [ ] 能主动说出“58 target/559 例、84.7%、TSan 0 的测量条件与不能证明什么”。
- [ ] 能主动说出“`WalLog` 段内一次 fsync、跨段每段一次，切段还有段头/manifest 成本”。
- [ ] 能主动说出“`lsn_t` 是 int32，长期运行会溢出”。
- [ ] 能主动说出“Step 1 后默认 leader 读走 ReadIndex；follower 默认读返回 NOT_LEADER，只有 --stale-read 才本地旧读”。
- [ ] 能主动说出“fence 不是自动修复；重启/装快照都保留 FENCE，只有显式 Reset/重建才清”。

#### E. 表达演练（4 项）

- [ ] 30 秒：项目是什么、做对了什么、边界一句。
- [ ] 3 分钟：问题→顺序→有界→可运维→被证明→边界（六段式）。
- [ ] 10 分钟：画写链/选举链/快照安装链，每张图配一个失败分支。
- [ ] 被追问“你最大的坑/最大的债”时，能讲一个真 bug（FlushCommitted/UAF/快照不压缩内存）而不是背课文。

### 8.5 四周后的三个交付物

1. **一张 A4 总图**：三条链（写/选举/快照安装）+ 四个下标 + 三种失败；
2. **一页状态矩阵**：把 §5.9 换成你自己的话，贴墙；
3. **一次 30 分钟模拟面试录音**：按 §7 抽 10 题，重点听自己有没有说“不能声称”的话。

---

## 附录 A：代码地图

| 文件 | 职责 | 主要入口 | 对应测试 |
|---|---|---|---|
| `src/include/replication/raft_types.h` | `Role`/`RoleName` | — | 编译期/分层检查 |
| `src/include/replication/tcp_transport.h`、`.cpp` | Raft 核心、RPC 服务端/客户端、快照调度 | `ReplicaServer::Propose/Apply/Vote/StartElection/ReplicateOnce/AdvanceCommitLocked/Query/TakeSnapshot/InstallSnapshotChunk`、`TcpTransport::SendAppendEntries/RequestVote/Propose/Query/SqlQuery` | `election_test`、`prevote_test`、`log_replication_test`、`multi_node_test`、`cluster_faults_test` |
| `src/include/replication/wal_storage.h` | 落盘接口 | `Append/AppendBatch/Recover/RewindTo/Reset/TruncateBefore/SetBaseIndex` | `wal_file_test`、`wal_log_test` |
| `src/include/replication/wal_record.h`、`.cpp` | 记录格式/CRC 统一 | `EncodeRecord/DecodeRecord` | `wal_record_test`（golden 字节） |
| `src/replication/wal_file.cpp` | 单文件 WAL | `AppendBatch/Recover/RewindTo/Reset` | `wal_file_test` |
| `src/replication/wal_log.cpp` | 分段 WAL | `Open/AppendBatch/Rotate/Recover/TruncateBefore/RewindTo/Reset/SaveManifest` | `wal_log_test`（15 项） |
| `src/replication/wal_writer.cpp` | 组提交 | `Append/AppendBatch/ResetAtBase/TruncateStorage/Stop` | `wal_file_test.GroupCommitBatchesFsyncs`、`compaction_test` |
| `src/replication/hard_state.cpp` | term/voted_for 持久化 | `Save/Load` | `durability_test` |
| `src/include/replication/state_machine.h` | 状态机接口 + KV/LogPrefix 实现 | `Apply/Serialize/Restore/Reset/Query` | `snapshot_state_test` |
| `src/replication/snapshot_file.cpp` | v1 快照 | `Write/Read` | `snapshot_test` |
| `src/replication/snapshot_store.cpp` | v2 世代快照 | `Save/Load/Scan/ReadGeneration/CleanupBroken` | `snapshot_state_test`、`chunked_snapshot_test` |
| `src/replication/metrics.cpp`、`http_server.cpp`、`startup.cpp`、`log.cpp`、`config.cpp` | 指标/探针/校验/日志/配置 | `SetMetrics`、`ValidateConfig`、`Logger::Event` | `metrics_test`、`startup_test`、`log_test` |
| `src/bustub_replica/sql_command.cpp` | SQL envelope | `SqlCommand::Encode/Decode`、`IsReadOnlySql` | `sql_command_test`（4 项） |
| `src/bustub_replica/sql_state_machine.cpp` | SQL 状态机/fence/去重/物理快照 | `Apply/ExecuteLeaderSql/ExecuteLocalSql/Serialize/Restore/FenceLocked` | `sql_state_machine_test`（15 项） |
| `tools/replicationd/replicationd.cpp` | KV 副本进程 | main/信号/快照线程/`--check-config` | `verify_p4.sh` |
| `tools/bustub-replica/main.cpp` | SQL 副本进程 + SQL handler | `SetSqlHandler`、写/读/fence 分支 | SQL demo |
| `tools/raftctl/raftctl.cpp` | 运维客户端 | `--status/--leader/--propose/--query/--snapshot` | `verify_p4.sh`、`verify_backup.sh` |
| `test/recovery/dst_sim.h`、`dst_test.cpp` | DST 模型 + 突变校准 | `RunUntilQuiet/AdvanceCommit/Crash` | `dst_test`（8 项） |
| `test/recovery/fault_injection_test.cpp` | `FaultyWalStorage`（实现在 `src/replication/fault_injection.cpp`） | 注入 append/recover/reset/rewind 失败 | `fault_injection_test` |
| `scripts/linux/*` | CI/演练/备份/重建 | `ci.sh`、`verify_p4.sh`、`verify_p5.sh`、`backup_snapshot.sh`、`rebuild_sql_replica.sh` | CI |

## 附录 B：证据命令与资料索引

### B.1 命令 → 期望

| 命令 | 期望 |
|---|---|
| `ctest --test-dir build-linux -R 'WalLogTest'` | 15 项全过（Linux） |
| `ctest --test-dir build-linux -R 'SnapshotStateTest'` | 10 项全过 |
| `ctest --test-dir build-linux -R 'ChunkedSnapshotTest'` | 6 项全过（Windows 5 项） |
| `ctest --test-dir build-linux -R 'DstTest'` | 8 项全过（40 种子 + 突变） |
| `SOAK_SECONDS=20 bash scripts/linux/verify_p5.sh 24100` | 三副本 `log=commit`，最大 RSS/线程数打印 |
| `bash scripts/linux/verify_backup.sh` | `ALL PASS：在线快照备份 + 恢复闭环` |
| `bash scripts/linux/verify_p4.sh 21000` | SIGTERM/kill -9/滚动重启/备份恢复均 exit 0 |
| `raftctl --port 7000 --port 7001 --port 7002 --status`（端口按集群填） | 每个节点 `role= leader= term= log= commit=` |

> 命令/脚本会随仓库演进；以 `scripts/linux/README.md` 与 `ctest -N` 为准。

### B.2 本文件整合的源材料

| 源材料 | 吸收的内容 | 在本文件的位置 |
|---|---|---|
| [bustub-replication-p0-p5-guide-zh.md](../bustub-replication-p0-p5-guide-zh.md) | P0–P5 机制、代码级附录、验收矩阵、锁/错误语义 | §1、§2、附录 A |
| [全项目代码阅读顺序-BusTub核心+复制层.md](../全项目代码阅读顺序-BusTub核心+复制层.md) | 两层七段地图、LogManager 接线边界、自测题与避坑 | §1.9、§8 |
| [时序图-Raft操作代码级.md](../时序图-Raft操作代码级.md) | 写/Apply/选举/心跳/读/快照/安装/恢复/停机时序 | §1.4–1.5、§2.5、§4.2 |
| [SQL复制MVP实现说明.md](../SQL复制MVP实现说明.md) | 命令级 MVP、envelope、读/事务/fence/去重/物理快照、28 个单测 | §3、§5 |
| [架构设计-BusTub与复制层融合方案.md](../架构设计-BusTub与复制层融合方案.md) | 三条融合路线、目标架构、五个坑、测试矩阵 | §5.1–5.5、§6 |
| [实施方案-BusTub与复制层融合-Phase0-4.md](../实施方案-BusTub与复制层融合-Phase0-4.md) | Phase 退出条件、接口草案、每阶段风险 | §5.3–5.5 |
| [七个缺口-具体解决方案.md](../七个缺口-具体解决方案.md) | 7 个缺口的方案/代码落点/排期 | §5.2–5.6 |
| [落地改造建议.md](../落地改造建议.md) | P0/P1 改造项、风险表述、面试讲法 | §2.2、§5.9 |
| [优化评审-实际使用与代码整洁度.md](../优化评审-实际使用与代码整洁度.md) | U1–U15/C1–C12 债、Top10、目标 A/B 路线 | §5.8 |
| [目标B短周期落地-在线备份-认证-ReadIndex.md](../目标B短周期落地-在线备份-认证-ReadIndex.md) | 在线备份 MVP、token/metrics/fault RPC、严格 ReadIndex、lease | §4.3–4.7 |
| [产品化设计_快照_WAL_指标部署.md](../产品化设计_快照_WAL_指标部署.md) | 快照/WAL/指标产品化目标与实施记录 | §2.5、§4.1 |
| [指标说明.md](../指标说明.md) | 指标口径/告警/边界 | §2.3 |
| [代码文件导读-功能串联.md](../代码文件导读-功能串联.md) | 逐文件职责/调用关系/影响面 | 附录 A |
| [interview/深水区问题库-分布式系统与数据库内核.md](../interview/深水区问题库-分布式系统与数据库内核.md) | 深水题风格、代码级追问、危险答案范式 | §7 |
| [interview/项目完成版-面试问题清单.md](../interview/项目完成版-面试问题清单.md) | 最新数字口径、必须承认的边界 | §0.2、§7F、§8 |
| [interview/面试视角-复制层项目.md](../interview/面试视角-复制层项目.md) | 简历/自述/高频陷阱/数字卡 | §8.5 |
| `面试资料/06_分布式系统与论文/论文与卡片总索引.md` | 论文/卡片/PDF 对照 | §6 |
| `面试资料/06_分布式系统与论文/新论文_针对Step4-6/README.md` 及 5 张卡片 | ARIES/Aurora/Calvin/FoundationDB/RaftThesis 的项目映射 | §6.1 |
| `面试资料/06_分布式系统与论文/MIT6.824_Raft_Lab六周学习手册.md` | Lab 3A–3D/4/5 与项目代码对照 | §6.3 |
| `面试资料/06_分布式系统与论文/近年论文_分布式存储方向/11_Raft近三年改进/` | lease/本地读/成员变更/验证方向 | §6.4 |

### B.3 路径约定

- 本文件位于 `docs/整合/`，链接到 `docs/` 下文件一律用 `../` 相对路径；
- **面试资料**（`面试资料/...`）按要求用行内代码，不做 Markdown 链接；
- 同系列文档：[00_总纲.md](00_总纲.md)、[01_Linux学习与排障.md](01_Linux学习与排障.md)、[02_BusTub内核学习.md](02_BusTub内核学习.md)、[04_面试与论文.md](04_面试与论文.md)；
- 同系列阅读顺序：01 Linux → 02 BusTub 内核 → 03 本文 → 04 面试与论文；若路径变动，用行内 `docs/整合/` 定位。

### B.4 维护说明（改代码后怎么更新本文）

1. 先跑 `bash scripts/linux/ci.sh`（或至少相关单测），以**当前**测试计数/覆盖率为准；
2. 行号会漂移：正文以函数名为锚点，改代码后优先核对函数是否改名/拆分；
3. 新增消息类型/指标时，同步更新 §1.8、§2.3、§4 对应表；
4. 状态标记变化（✅/🟨/📐/⛔）必须同时更新 §5.9 总表，避免“文档说已做、代码没做”；
5. 面试数字口径以 [interview/项目完成版-面试问题清单.md](../interview/项目完成版-面试问题清单.md) §0 为准。

## 附录 C：一页速查

```text
写 ：Propose → LogStore → WalWriter(组提交) → fsync → 多数派 → commit → Apply → ACK
读 ：Query（仅 leader）→ 读时刻空 AppendEntries 多数派确认 → 读点=最新 commit → 等 last_applied → 状态机
选举：RaftLoop 10ms → PreVote（不抬 term）→ 多数派 → 正式投票（先落盘）→ LEADER → no-op
恢复：快照 Restore → WAL 只读尾部 → 未提交尾部等 leader 追认 → commit=last_applied=base
快照：StateMachine::Serialize → snap-<index>/{MANIFEST,state.bin} → tmp+fsync+rename → 保留 2 代
安装：64 KiB 分块 + offset/CRC/next_offset；三阶段；每轮预算；失败才节流
WAL ：wal-<start>.log + CURRENT；懒切段；GC 删整段；回退只截目标段
SQL ：SQLC v2 命令 → Raft 多数派 → leader 执行 → follower 同序执行 → request_id 去重 → 失败 fence
读  ：默认 leader 读走 ReadIndex；--stale-read 本地旧读；--read-follower 取 read_index + min_apply_index
部署：--check-config / SIGTERM 排空 / --log-json / --bind / systemd+K8s / raftctl
验证：58 target/559 例 / 28 崩溃点 / 20s soak 244 / 网络混沌 21+4+4 / 分区+线性一致 / DST 40 种子+突变
边界：无成员变更、无 mTLS、无 PITR；命令级非 WAL 记录级；lease 默认关；int32 上限
```



