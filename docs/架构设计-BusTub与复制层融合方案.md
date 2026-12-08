# 架构设计：把 BusTub 与复制层真正拼成一个系统

> 目标假设：你说的“完美结合”是指——
> **SQL 客户端连任意副本，写请求由 leader 执行并复制到多数派，leader 挂了能自动切，
> 所有副本的表/索引/目录状态一致，读有明确一致性语义，快照/恢复可用。**
>
> 先说结论：这不是“把 `ReplicaServer` 塞进 BusTub”就能完成；它是**把单机数据库改造成
> 基于 Raft 的复制数据库**。可以分阶段做，但要先统一四件事：
> **日志（谁是唯一真相）、提交（事务在哪一刻算提交）、apply（副本怎么改表/索引）、快照（怎么搬状态）。**
>
> 当前仓库的现状是：BusTub 单机 SQL 内核（P0–P4）完整；复制层是独立 `replicationd` + KV 状态机；
> 两者只有 `LogManager::AttachReplicatedWal` 这一条 **进程内 harness** 接线。
> 所以“结合”不是补一个接口，而是要补一条端到端链路。

---

## 1. 当前缺口（按严重程度排序）

| # | 缺口 | 现状 | 后果 |
|---|---|---|---|
| 1 | **没有 SQL 状态机** | 网络复制层 apply 的是 `KvStateMachine`/`LogPrefixStateMachine` | SQL 表/索引不会被复制 |
| 2 | **两套 WAL** | BusTub `LogManager` 本地 WAL + Raft `WalLog` | 双写、双 fsync、顺序/恢复边界不一致 |
| 3 | **事务提交没有 Raft 屏障** | `TransactionManager::Commit` 本地分配 `commit_ts` | 提交记录可能未过多数派就返回成功 |
| 4 | **索引/目录不在 WAL 里** | `LogRecovery` 主要 redo table heap；B+Tree 页变更没有完整日志 | follower 重放后索引可能不一致 |
| 5 | **执行与日志顺序未定义** | 执行器先改 BufferPool/table，WAL 何时写、何时等多数派没有统一约束 | leader 崩溃可能“改了但没复制”或“复制了但没 apply” |
| 6 | **没有 SQL 快照** | 复制层快照是 KV map 字节；BusTub 没有整库 checkpoint/安装 | 落后副本无法追、恢复点不成立 |
| 7 | **没有客户端路由/重试** | `bustub-shell` 本地连接 | leader 切换后客户端不会重连/重放 |
| 8 | **锁/undo/事务表不跨节点** | `LockManager`、`TransactionManager` 都是进程内 | 失败事务、锁、MVCC 可见性在切主后不可恢复 |
| 9 | **没有 DDL/目录复制** | `CREATE TABLE` 等只改本地 catalog | follower 不认识表 |
| 10 | **没有端到端测试** | 143 个测试都是复制层/KV；SQL+网络 Raft 无集成测试 | 不能声称“分布式 SQL 可用” |

> 关键认知：**复制层正确 ≠ SQL 复制正确**。Raft 只保证“日志顺序一致”；
> 表、索引、catalog、事务可见性必须由 apply 层保证一致。

---

## 2. 三条融合路线（先选一条，不要混）

### 路线 A：WAL 记录级复制（log shipping）

```text
SQL 执行器 → BusTub LogRecord（扩展 index/catalog 字段）
           → Raft 日志（payload = 序列化 LogRecord）
           → 多数派 fsync/commit
           → 各副本 apply（redo table heap + index + catalog）
```

- **优点**：最接近现有 `LogManager::AttachReplicatedWal`；Raft 日志就是 WAL；恢复可复用 `LogRecovery`。
- **缺点**：必须补 index/catalog 日志；page/RID 分配必须确定性；事务/undo 记录要完整。
- **适合**：想复用 ARIES 思路、做“物理/逻辑混合日志复制”。

### 路线 B：事务/命令级状态机复制

```text
SQL 客户端 → leader 解析/计划 → 生成逻辑操作（或 SQL + 参数）
           → Raft 日志（BEGIN/操作/COMMIT）
           → 各副本按同一顺序执行同一操作（apply）
```

- **优点**：索引由执行器自己维护，天然一致；不依赖物理页布局。
- **缺点**：要求执行确定性（优化器/并行/时间/随机数）；事务锁/回滚在副本上也要一致；DDL/结果集要处理。
- **适合**：愿意改造执行器、以“逻辑日志”为准。

### 路线 C：页级主备复制

- leader 刷脏页 → 传 page/WAL 到 follower；不是 Raft 日志，故障切换/一致性难做。
- **不建议**：既没有 Raft 的选举/提交语义，又要处理 torn page/双写。

**建议**：
- **MVP 选 A**（复用现有 WAL/恢复，最快闭环），但必须补 index/catalog 日志；
- 如果发现物理日志太难，再退到 **B 的“存储操作级逻辑日志”**（Insert/Delete/Update + index delta），
  而不是直接复制 SQL 文本。

---

## 3. 目标架构（推荐：每副本一个进程，SQL + Raft 同进程/同机）

```text
                    SQL client / shell / proxy
                              |
                 (leader 路由；失败重试/事务重放)
                              v
        +-------------------------------------------+
        |  bustub-replica (每副本一个进程)           |
        |                                           |
        |  SQL frontend (parser/planner/executor)    |
        |        |                                  |
        |  TransactionManager / LockManager          |
        |        |                                  |
        |  Replicated WAL Adapter  <---- Raft node   |
        |        |                         |         |
        |  BusTub storage (BufferPool/Table/B+Tree)  |
        |        |                                  |
        |  Apply thread  <---- committed log entries |
        |        |                                  |
        |  Checkpoint / Snapshot manager             |
        +-------------------------------------------+
                 |                    |
          local DB files        Raft WAL/snapshots
```

部署二选一：

| 方案 | 说明 | 取舍 |
|---|---|---|
| **嵌入式 Raft**（推荐） | 每个副本进程同时跑 BusTub + `ReplicaServer` 逻辑 | 少一次 RPC；但 SQL 崩 = Raft 崩，需进程内生命周期管理 |
| **Sidecar replicationd** | SQL 进程 + 独立复制进程 | 隔离性好；但 SQL 与 Raft 之间多一跳、要处理两个进程的崩溃一致性 |

**关键原则**：
1. **只有一份权威日志**：Raft WAL 或 BusTub WAL 二选一，另一个只能做派生/缓存；
2. **提交点是 Raft commit index**，不是本地 `commit_ts`；
3. **apply 必须确定性**：同一 log index → 同一逻辑状态；
4. **leader 只做“日志 + 执行”中的一个权威动作**，不能既本地改完又让副本各自猜；
5. **快照是“某个 applied index 的整库状态”**，不是单表/KV 片段。

---

## 4. 需要改造的核心接口

### 4.1 日志层：`LogManager` → `ReplicatedLog`

现状：

```cpp
auto LogManager::AppendLogRecord(LogRecord *record) -> lsn_t;
void LogManager::AttachReplicatedWal(replication::ReplicatedWal *wal);
auto LogManager::WaitForReplicated(lsn_t lsn, int timeout_ms) -> bool;
```

问题：`ReplicatedWal` 是进程内 harness；网络复制走 `ReplicaServer`，没有 SQL 适配。

建议新增接口（概念）：

```cpp
class ReplicatedLog {
 public:
  virtual auto Append(const std::string &payload, lsn_t lsn) -> LogIndex = 0;
  virtual auto WaitCommitted(LogIndex index, int timeout_ms) -> bool = 0;
  virtual auto LastCommitted() -> LogIndex = 0;
  virtual auto IsLeader() -> bool = 0;
  virtual auto LeaderHint() -> std::string = 0;
};
```

- 生产实现：`RaftLogClient`（连 `replicationd`/内嵌 Raft）；
- 测试实现：现有 `ReplicatedWal`；
- `LogManager` 只依赖抽象，不直接依赖 harness。

### 4.2 事务层：提交必须有 Raft 屏障

```text
BEGIN
  ... 执行 DML，产生 LogRecord
COMMIT:
  1) 写 COMMIT 日志记录
  2) Append 到 Raft，等待多数派 commit
  3) 只有 Raft commit 成功，才返回 SQL 客户端“提交成功”
  4) 通知 apply 线程推进到该 commit index
  失败/超时：
  - 客户端收到“未知结果”，用 txn_id/request_id 重试
  - 服务端用去重表/事务状态返回同一结果，不能重复提交
```

要解决的问题：
- **`commit_ts` 不能用本地 wall clock/原子值各自生成**；用 Raft log index/leader epoch 派生，保证副本一致；
- `TransactionManager::running_txns_`/`Watermark` 要能按 apply 顺序推进；
- 失败事务的 undo/abort 也要作为日志记录复制（否则副本状态不同）；
- 客户端重试要幂等（`txn_id + statement_id` 去重）。

### 4.3 Apply 层：SQL 状态机

有两种 apply 粒度：

1. **物理/逻辑 WAL 记录**：decode `LogRecord`，redone table heap；**必须扩展 index/catalog 记录**；
2. **存储操作记录**：`Insert{table_oid, rid, tuple, index_deltas}`、`Delete`、`Update`、`DDL`；
   由 leader 执行器产生，follower 用同一套 storage 接口 apply。

无论哪种，都需要：

```text
apply(log_index):
  if log_index <= last_applied: return       // 幂等
  decode record
  apply to table heap + indexes + catalog
  advance last_applied
  update read/commit timestamps and watermarks
```

**apply 必须单线程/有序**；不能让多个线程乱序 apply。
**apply 期间不能持有 Raft 锁**；apply 慢会拉大 `raft_apply_lag`。

### 4.4 读路径：先 leader-only，再 follower read

阶段 1（MVP）：
- 所有 SELECT 走 leader；
- leader 先 ReadIndex/lease 确认，再等待 `last_applied >= read_index`，再执行查询；
- 保证 read-your-writes（写提交后 apply 到 leader 再返回）。

阶段 2：
- follower read：客户端带 `read_index`/lease，follower 等本地 `last_applied >= read_index` 后读；
- 需要处理 MVCC snapshot（BusTub `read_ts_`）与 Raft read index 的组合。

### 4.5 快照：整库 checkpoint + Raft InstallSnapshot

BusTub 没有现成的“整库快照”API，需要新增：

```text
TakeSqlSnapshot(at_applied_index):
  1. 暂停/屏障 apply（或拿全局 checkpoint 锁）
  2. ForceFlush WAL + 刷完 BufferPool 脏页
  3. 复制整个 DB 目录（catalog/table heap/index files）到 snapshot 世代目录
  4. 记录 at_applied_index / last_term / catalog version
  5. 原子 rename 发布；更新 Raft snapshot
  6. 之后才能 GC WAL
```

恢复：
```text
load snapshot (DB dir) → replay WAL/raft log from snapshot index+1
→ last_applied = snapshot index → 等 leader 追认 commit
```

注意：
- 快照必须包含 **索引文件、catalog、事务/undo 状态**（或保证可从表重建索引）；
- 快照期间不能有未提交事务写脏页；需要 checkpoint 边界；
- InstallSnapshot 到 follower 时要先停 apply，再替换 DB 目录（类似复制层现有 `apply_latch_`）。

---

## 5. 五个最难的坑（面试时重点讲）

### 坑 1：索引没有完整 WAL

当前 `LogRecovery` 主要 redo table heap；B+Tree 索引页的变更没有完整日志。
如果 follower 只 replay table heap，索引会和 leader 不一致，`SELECT ... WHERE indexed_col` 结果错误。

解决：
- 扩展 WAL：`INDEX_INSERT/INDEX_DELETE/INDEX_UPDATE`，记录 index oid/key/RID；
- 或在 apply 后按表重建索引（慢，但实现简单，适合 MVP）；
- 或改用命令级复制，让执行器在副本上维护索引。

### 坑 2：双 WAL

BusTub `LogManager` 本地 WAL + Raft `WalLog` 同时存在：
- 两次 fsync、两次序列化、两个恢复点；
- 崩溃时谁先谁后、哪个是真相不明确。

解决：
- 让 Raft WAL 成为唯一日志，BusTub `LogManager` 只做缓冲/适配；
- 或保留本地 WAL 作为 Raft 的“本地段”，但必须由 Raft 统一管理 base/commit；
- 绝不能“本地 WAL 先 ACK，再异步复制”。

### 坑 3：执行与日志的顺序

错误做法：

```text
执行器改 BufferPool → 写本地 WAL → 异步复制 → 返回客户端
```

崩溃/切主时可能出现“客户端看到成功，但多数派没有；或多数派有，但本地表已改/未改”。

正确方向：
- **日志先于数据**（WAL-before-data）；
- **多数派 commit 先于客户端 ACK**；
- leader 的本地 apply 也要以 commit index 为界，不能越过未提交条目刷脏页；
- 失败时 undo/abort 也要进日志。

### 坑 4：事务/锁/MVCC 在切主后怎么恢复

- leader 挂时，未提交事务可能持有锁、写了 undo、改了页；
- 新 leader 必须从**已提交日志 + 快照**恢复；
- 未提交事务要 abort/回滚（undo 日志或重启恢复）；
- 客户端重试必须幂等；
- 事务 ID 不能只用本地计数器，需全局唯一/可重放。

### 坑 5：SQL 快照/DDL/索引的原子发布

- 快照必须对应一个确定的 applied index；
- 快照目录必须原子发布（tmp→fsync→rename）；
- 目录里的 catalog、表页、索引文件必须同一代；
- DDL 也要复制，否则恢复后 catalog 不匹配。

---

## 6. 分阶段落地路线（建议 8–12 周，1 人）

### Phase 0：语义与接口（约 1 周）

- 写清楚一致性目标：单 leader、事务原子性、读一致性、故障模型；
- 定义 `ReplicatedLog` 接口、日志记录格式、apply 边界；
- 定义客户端错误码：`NOT_LEADER`、`TIMEOUT`、`UNKNOWN_COMMIT`、`RETRY_SAFE`；
- 确定快照边界/恢复点。

**验收**：设计文档评审通过；无代码。

### Phase 1：网络 Raft WAL + leader-only SQL（约 2–3 周）

- `RaftLogClient` 接网络 `ReplicaServer`；
- `LogManager` 通过它 Append/WaitCommitted；
- SQL 只跑在 leader；follower 只存日志（不 apply，或 apply 到 KV 验证）；
- 客户端路由到 leader；失败返回 `NOT_LEADER`；
- 写提交后返回。

**验收**：
- 3 副本 SQL 写入，leader 挂后重启，日志不丢；
- 未提交事务不会返回成功；
- 无索引一致性要求（follower 暂不读）。

### Phase 2：SQL apply（表 + 索引 + catalog）（约 3–4 周）

- 补齐 index/catalog 日志或重建索引；
- follower apply 线程；
- apply 幂等/顺序/水位；
- 查询只在 leader；对比 leader/follower 表页和索引。

**验收**：
- 相同 SQL 历史后，leader/follower 表内容一致；
- 索引扫描结果一致；
- 崩溃恢复后继续追平。

### Phase 3：故障切换 + 客户端重试（约 2–3 周）

- leader 选举后客户端重连；
- 未提交事务 abort/undo；
- 重试幂等（txn_id/request_id）；
- 读 ReadIndex；
- 分区/旧 leader 读测试。

**验收**：
- kill leader 后自动切，客户端重试成功；
- 重复请求不产生双写；
- 未提交事务不复活。

### Phase 4：整库快照 + InstallSnapshot（约 2–3 周）

- checkpoint：刷脏页、复制 DB 目录、原子发布；
- Raft snapshot 携带 SQL 快照；
- 落后副本装快照后继续追；
- WAL GC 与快照引用计数。

**验收**：
- 新副本从空目录装快照，查询结果一致；
- 快照期间崩溃不产生半代状态；
- 备份/恢复脚本可用。

### Phase 5：生产化（持续）

- 成员变更、mTLS/RBAC、PITR/WAL 归档、限流/多租户；
- 性能：组提交、pipeline、apply 并行、读批处理；
- 7×24 演练/监控/告警。

---

## 7. 端到端数据流（目标状态）

### 写

```text
client --SQL--> leader frontend
  → parse/plan/execute → LogRecord(s) + index/catalog deltas
  → Raft Append(payload) → leader local WAL fsync
  → replicate to majority → commit_index advance
  → ACK only after commit
  → apply on leader/followers (ordered, idempotent)
  → client sees "committed index"
```

### 读（leader-only 阶段）

```text
client --SELECT--> leader
  → ReadIndex/lease 确认 leader
  → wait last_applied >= read_index
  → execute MVCC read at read_ts
  → return
```

### 切主

```text
old leader dies
  → followers elect new leader
  → new leader 从 snapshot + committed log 恢复
  → 未提交事务 abort/undo
  → client 重连，拿到 leader hint
  → 重试（幂等）或返回 UNKNOWN_COMMIT
```

---

## 8. 测试矩阵（必须补）

| 类别 | 用例 |
|---|---|
| SQL 正确性 | INSERT/SELECT/UPDATE/DELETE、索引扫描、聚合、JOIN |
| 事务 | 提交/回滚、冲突、死锁、重复请求、超时重试 |
| 复制 | 3/5 副本、leader 挂、少数派、网络分区、旧 leader |
| apply | 乱序/重复/幂等、apply lag、并发读 |
| 崩溃 | 写前/fsync 前/后、commit 前/后、apply 前/后、快照中 |
| 快照 | 安装、恢复、WAL GC、半代快照 |
| DDL | 建表/删表/索引变更后的复制与恢复 |
| 索引 | B+Tree 分裂/合并、唯一键、范围扫描 |
| 客户端 | 重连、重试、NOT_LEADER、UNKNOWN_COMMIT |
| 性能 | 写延迟/吞吐、读延迟、apply lag、快照传输 |

**核心断言**：
- 已提交事务不丢；
- 任意副本最终 apply 到同一 log index 后，逻辑状态一致；
- 读不返回未提交数据；
- 重试不产生双写；
- 快照恢复后状态 = 快照点。

---

## 9. 最小可交付 MVP（如果只有 2–3 周）

只做 **leader-only + 日志复制 + 表/索引 apply + 手动切主**：

1. 单 leader，所有 SQL 写/读走 leader；
2. `LogManager` 通过 `RaftLogClient` 等多数派；
3. 复制 BusTub LogRecord + **索引操作**；
4. follower apply table heap/index；
5. 客户端 leader 路由 + 重试；
6. 不做 follower read/自动快照/成员变更。

这样能诚实地说：

> “我把 BusTub 的 SQL 写路径接到了 Raft 日志，leader 提交前等多数派，follower 按序 apply 表/索引；
> 读走 leader ReadIndex；leader 挂后手动切主、客户端重试。自动选举/快照/多租户还没做。”

---

## 10. 什么才算“完美结合”（验收清单）

- [ ] 写：多数派 commit 前绝不 ACK；
- [ ] 事务：原子性跨节点、失败可 abort、重试幂等；
- [ ] 表/索引/catalog：所有副本一致；
- [ ] 读：leader 线性一致读；可选 follower read；
- [ ] 切主：自动选举、客户端重连、未提交事务清理；
- [ ] 快照：某个 applied index 的整库状态，可安装/恢复/WAL GC；
- [ ] 崩溃：任意点崩溃后，只能看到“已提交”或“未提交”，没有第三种；
- [ ] 可观测：SQL 指标 + Raft 指标 + trace id 能串起来；
- [ ] 测试：上述矩阵有自动化证据；
- [ ] 边界：明确“没有 mTLS/成员变更/PITR/多租户”等未做项。

---

## 11. 一句话总结

> BusTub 是“单机 SQL 引擎”，复制层是“独立 Raft KV 日志”；
> 结合的关键不是网络打通，而是**统一日志、定义提交点、实现 SQL apply、做整库快照**。
> 先做 leader-only 的 WAL 记录复制 + 表/索引 apply，再补切主/快照/读扩展；
> 不要一开始就追求“完全透明”，否则会在索引、事务、快照三个坑里同时失控。
