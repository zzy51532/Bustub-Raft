# BusTub 与 Raft 复制层：还能连接得多紧？

> 2026-11-25。基于当前代码的真实接缝，分析“更紧密集成”的空间、代价和顺序。
> 结论先说：**空间很大，但网络不是瓶颈；瓶颈在 BusTub 的存储/事务语义。**

---

## 0. 先给结论

当前仓库不是“没有接”，而是**接了三条不同的线**：

| 线 | 入口 | 复制对象 | follower 是否真的执行/保存 BusTub 状态 |
|---|---|---|---|
| A. 独立复制进程 | `replicationd` + `KvStateMachine/LogPrefixStateMachine` | KV payload / 日志前缀 | 否（不碰 BusTub SQL） |
| B. WAL 搬运（内存/TCP） | `LogManager::AttachReplicatedWal` + `ReplicatedWal` | BusTub `LogRecord` 字节 | **只保存 WAL，不 apply 到 BusTub** |
| C. SQL 命令复制 | `bustub-replica` + `SqlCommandStateMachine` | SQL 文本命令 | 是（follower 重放 SQL） |

所以现在最紧的是 **C（命令级）**；B 看起来最像“WAL 级”，但只是**日志搬运原型**，不是数据库状态机复制。

> 一句话：**还能更紧，但“把 LogManager 接到 Raft”只是第一步；真正难的是让 follower 用 WAL 重建出同一份表/索引/catalog/事务状态。**

---

## 1. 当前代码里的真实接缝

### 1.1 `LogManager::AttachReplicatedWal`（已有，但只到“日志层”）

`src/include/recovery/log_manager.h`：

```cpp
void AttachReplicatedWal(replication::ReplicatedWal *wal);
auto AppendLogRecord(LogRecord *log_record) -> lsn_t;
auto WaitForReplicated(lsn_t lsn, int timeout_ms = 5000) -> bool;
```

`src/recovery/log_manager.cpp` 的 `AppendLogRecord`：

1. 分配 LSN、写本地日志缓冲；
2. 复制出这条 WAL 的字节；
3. 若 `replicated_wal_ != nullptr`，调用 `ReplicatedWal::Append(payload, lsn)`；
4. 多数派确认后才返回 LSN；否则返回 `INVALID_LSN`。

这条接缝已经能跑：

- `test/recovery/log_replication_test.cpp`：9 个测试；
- `tools/replication-demo/`：BusTub leader + 3 个 `replicationd` follower，真实 socket 复制；
- `tools/replicationd/`：follower 保存 WAL/KV payload。

**但它没有做到的**：

- follower 只是把 WAL 存下来，**没有 BusTub 实例去 apply**；
- 没有 catalog/DDL 记录，无法从 WAL 恢复表定义；
- 没有 index 记录，B+Tree 索引不会跟着 WAL 重建；
- `ReplicatedWal` 是独立共识实现（默认内存副本，也可 TCP 到 replicationd），不是 `bustub-replica` 使用的 `ReplicaServer`；
- 没有快照/checkpoint 把 WAL 前缀裁掉；
- WAL 记录是 BusTub 的物理格式，follower 必须理解 BusTub 页布局。

### 1.2 `bustub-replica` 的命令级复制（当前主路径）

`SqlCommandStateMachine`：

- Raft 日志里是 SQL 文本 envelope（`SqlCommand`）；
- leader 提交后执行 SQL；
- follower `Apply` 重放同一条 SQL；
- 物理快照（catalog + DB 文件 + 索引重建）已落地；逻辑 dump 仅 fallback；
- 有 request_id 去重、fence、txn_id、follower read。

**边界**：

- 依赖 SQL 执行确定性；
- 索引由执行器自然维护，WAL 里没有 index；
- 事务是单会话；
- 快照是 catalog + DB 文件，不是页级增量；
- BusTub 自己的本地 WAL 在 `BusTubInstance` 里 `enable_logging=false`，所以 SQL MVP 只有 Raft WAL，没有 BusTub WAL。

---

## 2. 关键缺口：不是“接不上”，而是接上后会破坏语义

### 2.1 WAL 顺序：TableHeap 是“先改页、后写日志”

`src/storage/table/table_heap.cpp` 的 `InsertTuple`：

```cpp
auto slot_id = *page->InsertTuple(meta, tuple);   // 先改页
if (ShouldLog(...)) {
  LogRecord record(... INSERT ...);
  log_manager_->AppendLogRecord(&record);         // 后写 WAL
}
```

`UpdateTupleInPlace` 同样先 `UpdateTupleInPlaceUnsafe`，再 `AppendLogRecord`。

**后果**：

- `AppendLogRecord` 返回 `INVALID_LSN`（多数派失败）时，页已经改了；
- 调用方没有检查返回值（`InsertTuple` 只看 RID）；
- 如果 Raft 失败，本地会出现“页已变、日志未提交”的状态；
- 崩溃恢复可能把未提交的页变更当成已发生。

要做 WAL 级复制，必须先改成 **log-before-apply**（或先写 pending/undo，提交后再发布）。

### 2.2 事务提交：先标 COMMITTED，再等多数派

`TransactionManager::Commit`：

- 先把 txn 标成 `COMMITTED`、推进 `commit_ts`、更新 `running_txns_`；
- 再 `AppendLogRecord(COMMIT)` + `WaitForReplicated`；
- 失败时抛异常，但事务状态已经改了一半。

**后果**：

- 客户端看到 commit 失败，但本地事务状态/可见性可能已经提交；
- 重试会重复/冲突；
- 需要 commit 记录在多数派确认后再发布事务状态，或失败时能撤销。

### 2.3 索引：B+Tree 没有 WAL

`InsertExecutor`：

```cpp
auto rid = table_->InsertTuple(...);          // TableHeap 写 INSERT 日志
txn->AppendWriteSet(...);
for (index : indexes) index->InsertEntry(...); // 索引没有日志
```

**后果**：

- follower 重放 WAL 只能恢复表堆，B+Tree 索引不会一致；
- 命令级复制靠“重放 SQL”重建索引，所以绕过了这个问题；
- WAL 级复制必须二选一：
  1. 新增 index log record（index_oid/key/RID/op）；
  2. apply 后重建索引（慢，且要 barrier/幂等）。

### 2.4 Catalog/DDL：Catalog 是内存对象

`src/include/catalog/catalog.h` 明确写：

> “The Catalog is a non-persistent catalog...”

`CreateTable` 在内存里建 `TableInfo`，没有持久化 schema/root page 的机制。

**后果**：

- 只复制 WAL，follower 不知道“这个 RID 属于哪张表、schema 是什么”；
- 只拷 `bustub.db`，恢复不出 catalog；
- 物理 checkpoint 必须先解决 catalog 序列化。

### 2.5 读/事务时间戳：各副本各自生成

BusTub `commit_ts`/`read_ts` 是本地事务管理器生成的；命令级复制没有复制时间戳。

**后果**：

- “同一份逻辑数据”在副本上 MVCC 可见性可能不同；
- follower read 即使等到 apply 水位，读到的 `read_ts` 也不一定是 leader 的语义；
- 更紧的集成需要：
  - `commit_ts` 由 Raft log index/leader epoch 派生；
  - 或复制 commit_ts，并在 apply 时使用；
  - follower read 用 leader ReadIndex + 快照读版本。

### 2.6 重复 WAL/fsync

- BusTub `LogManager` 有自己的日志缓冲/刷盘线程；
- Raft 层 `WalLog/WalWriter` 也有 WAL/fsync；
- 命令级 MVP 关掉 BusTub logging，只用 Raft WAL；
- WAL 级集成如果同时保留两套，会出现双写/双 fsync/两套恢复真相。

**更紧的第一原则**：**只能有一个 WAL 是权威**，另一个要么删掉，要么作为缓存。

---

## 3. 可以连接的五个层次

### Level 1：控制面收紧（低风险，1–2 周）

- 所有 SQL 读默认走 `ReadIndex`（或显式声明 stale）；
- 返回 `applied_index/read_index`，客户端可判断新鲜度；
- commit/abort 失败时回滚本地事务状态，不留下“已提交但未复制”；
- 指标把 `raft_commit_index/apply_index` 和 SQL 请求关联；
- 不改变“命令级复制”本质，但语义更硬。

**价值**：面试/演示能说“SQL 读不是拍脑袋本地读”。

### Level 2：事务/会话收紧（中风险，2–4 周）

- `BEGIN/COMMIT/ABORT` 作为 Raft 日志的一部分（现在已有部分）；
- `txn_id` 进 Raft 命令，follower 维护本地 txn；
- `commit_ts` 来自 Raft index/leader epoch；
- 新 leader abort 遗留事务，客户端能查“提交/回滚/未知”；
- 多 session manager（per-session `Transaction*` + `ExecuteSqlTxn`）。

**价值**：事务语义从“同会话命令重放”升级为“可恢复事务”。

### Level 3：WAL 记录级（高风险，4–6 周）

把 `LogManager` 真正接到 `ReplicaServer`（不是独立 `ReplicatedWal`）：

```text
BusTub executor
  → LogRecord（INSERT/UPDATE/DELETE/NEWPAGE/INDEX/CATALOG）
  → Raft log entry
  → majority commit
  → leader apply / follower apply
```

必须先做：

1. log-before-apply（TableHeap/Executor 改顺序）；
2. index log record；
3. catalog/DDL 持久化；
4. `LogRecovery` 能按 table/catalog 重放到 BusTub；
5. commit 记录与事务状态发布顺序；
6. 快照/checkpoint 裁 WAL。

**这是“真正紧”的路线，但工作量在存储层，不在 Raft 层。**

### Level 4：物理 checkpoint（高风险，3–4 周）

- 用 `CheckpointManager`：阻塞事务 → ForceFlush WAL → FlushAllPages；
- catalog 序列化（schema/root page/index metadata）；
- 复制 db 文件/索引文件 + manifest/CRC；
- `SnapshotStore` 支持目录型快照；
- WAL GC 与快照引用计数。

**这是 Level 3 的前置条件**：没有物理快照，WAL 无限增长。

### Level 5：融合运行时（最高风险）

- 合并 `ReplicatedWal` 和 `ReplicaServer`：只保留一套 Raft/WAL；
- BusTub 进程内嵌 Raft（已经部分这样做 `bustub-replica`）；
- 统一的 group commit/fsync；
- 健康/fence 反馈到 Raft 选举；
- 统一 trace/metrics。

**价值**：少一套 WAL、少一套线程、少一套恢复逻辑；**风险最大**，不建议先做。

---

## 4. 推荐顺序

```text
第 1 步：Level 1（读/失败/指标）
  → 成本最低，立刻让回答更严谨

第 2 步：Level 2（事务/session/commit_ts）
  → 补上“事务恢复”语义

第 3 步：Level 4 的 catalog 序列化 + CheckpointManager
  → 为 WAL 级/物理快照铺路

第 4 步：Level 3 WAL 记录级
  → 先只支持 INSERT/UPDATE/DELETE；DDL 继续走 SQL 命令
  → apply 后重建索引；再逐步加 index log

第 5 步：Level 5 融合运行时
  → 最后做，不建议在简历项目周期内做
```

**不要一上来做 Level 3**：会同时遇到“日志顺序、索引、catalog、事务时间戳”四个坑。

---

## 5. 最值得先做的三个小改动

1. **把默认 SQL 读改成 ReadIndex 读**（或显式 stale 开关）；
2. **`AppendLogRecord` 失败时让事务进入 abort/tainted，而不是继续改页**；
3. **给 `InsertExecutor/UpdateExecutor` 的索引维护加“失败可重建”屏障**（为 WAL 级铺路）。

这三个不改复制模型，但会让“更紧”变得可验证。

---

## 6. 一句话回答

> 还能更紧，但紧的顺序应该是：
> **先紧读/事务语义 → 再紧 checkpoint/catalog → 最后紧 WAL 数据面**。
> 直接说“把 LogManager 接到 Raft 就完成了”是不对的：
> 当前 `AttachReplicatedWal` 只是 WAL 搬运，follower 并没有把这些记录 apply 成 BusTub 的表/索引/catalog。
