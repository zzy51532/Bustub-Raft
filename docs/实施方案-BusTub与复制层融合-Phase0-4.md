# 实施方案：BusTub × 复制层融合（Phase 0 → Phase 4）

> 前置假设：目标是把 BusTub 从“单机 SQL 引擎”改造成“**单 leader、多副本、WAL 日志复制、可切主、可快照**”的 SQL 复制系统。
> 本方案按 Phase 0–4 顺序执行；每个 Phase 都有**交付物、代码改动、验收测试、退出条件**。
>
> 核心路线：**WAL 记录级复制（Route A）**——leader 执行 SQL 并产生 BusTub WAL 记录，
> 记录经 Raft 复制到多数派后才算提交；follower 按序 apply 到自己的表/索引/catalog。
> 不采用“复制 SQL 文本”的命令级方案，避免优化器/执行器的非确定性。
>
> 提醒：Phase 0–4 结束时是“**可工作的 SQL 复制 MVP**”，不等于生产级分布式数据库；
> mTLS、多租户、成员变更、PITR、跨地域仍在 Phase 5 之后。

---

## 0. 总览：阶段、目标、退出条件

| Phase | 目标 | 关键交付 | 预计 | 退出条件 |
|---|---|---|---|---|
| P0 | 定语义/接口/日志格式 | ADR + 接口 + 测试骨架 | 1 周 | 设计评审通过，接口可编译 |
| P1 | leader-only SQL + Raft WAL 提交屏障 | `bustub-replica` 可跑 3 副本，写不丢 | 2–3 周 | kill leader 重启后已提交写不丢；follower 暂不读 |
| P2 | follower apply（表/索引/catalog） | leader/follower 表与索引一致 | 3–4 周 | 相同 SQL 历史后查询结果一致；崩溃可追平 |
| P3 | 切主 + 客户端重试 + leader 读 | 自动切主、客户端重连、重复请求幂等 | 2–3 周 | kill leader 后客户端重试成功；无重复写 |
| P4 | 整库快照 + InstallSnapshot + WAL GC | 新副本从快照追平；备份/恢复 | 2–3 周 | 空目录装快照后结果一致；快照中崩溃不产生半代状态 |

> 总周期约 **10–14 周**（1 人、熟悉代码后）。每阶段结束都保持 `scripts/linux/ci.sh` 全绿；
> 新功能默认关闭（`--enable-sql-replica`），不影响现有复制层/课程测试。

---

## Phase 0：语义、接口、日志格式（1 周）

### 0.1 必须先定下来的 8 个问题

1. **一致性目标**：单 leader；提交事务不丢；读默认 leader 线性一致；follower 读 Phase 4 后再开。
2. **事务范围**：P1–P2 只支持 **autocommit 单语句**；P3 加多语句事务；P4 加 DDL/索引变更。
3. **提交点**：Raft `commit_index` 覆盖到该事务的 COMMIT 记录，才算提交成功。
4. **失败模型**：crash-stop、非拜占庭、网络分区；时钟漂移只影响 lease（默认不用）。
5. **日志真相**：Raft WAL 是权威日志；BusTub 本地 WAL 在 P1 暂留但只做本地恢复缓存。
6. **apply 粒度**：一条 Raft entry = 一条 `SqlLogEnvelope`；envelope 内可带一条 BusTub LogRecord。
7. **快照边界**：`applied_index` + 整库目录（catalog/table/index）+ WAL base。
8. **客户端错误码**：`NOT_LEADER`、`TIMEOUT_UNKNOWN`、`ABORTED`、`RETRY_SAFE`。

### 0.2 新增接口（先编译通过，不接实现）

建议新增目录 `src/include/bustub_replica/` 与 `src/bustub_replica/`，避免污染复制层 core：

```cpp
// src/include/bustub_replica/replicated_log.h
namespace bustub::replica {

enum class AppendStatus : uint8_t { kOk, kNotLeader, kTimeout, kRejected };

struct AppendResult {
  AppendStatus status{AppendStatus::kRejected};
  int log_index{-1};
  int term{0};
  int leader_id{-1};
};

class ReplicatedLog {
 public:
  virtual ~ReplicatedLog() = default;
  virtual auto Append(const std::vector<char> &payload, lsn_t lsn) -> AppendResult = 0;
  virtual auto WaitCommitted(lsn_t lsn, int timeout_ms) -> bool = 0;
  virtual auto IsLeader() const -> bool = 0;
  virtual auto LeaderId() const -> int = 0;
};

}  // namespace bustub::replica
```

```cpp
// src/include/bustub_replica/sql_log.h
namespace bustub::replica {

enum class SqlLogKind : uint8_t { kBusTubRecord = 1 };
constexpr uint32_t kSqlLogVersion = 1;

struct SqlLogHeader {
  uint32_t version{kSqlLogVersion};
  SqlLogKind kind{SqlLogKind::kBusTubRecord};
  uint32_t header_size{0};
  int64_t txn_id{0};
  lsn_t lsn{INVALID_LSN};
  uint32_t payload_size{0};
  uint32_t payload_crc{0};
};

}  // namespace bustub::replica
```

> 编码约定：小端；CRC32；header 先定长，payload 是 BusTub `LogRecord` 的原始字节。
> 不要直接把 `LogRecord` C++ 结构体 memcpy 进 Raft（有指针/编译器布局），沿用现有序列化字节。

```cpp
// src/include/bustub_replica/sql_replica.h
class SqlReplica {
 public:
  struct Options {
    int node_id{0};
    int port{0};
    std::vector<int> peer_ports;
    std::string db_dir;
    std::string raft_data_dir;
    std::string snapshot_dir;
    std::string hard_state_path;
    bool interactive{false};
  };

  auto Start(const Options &options) -> bool;
  void Stop();
  auto IsLeader() const -> bool;
};
```

### 0.3 对 BusTub 的最小接口改动

`src/include/recovery/log_manager.h`：

```cpp
namespace bustub::replica { class ReplicatedLog; }

class LogManager {
 public:
  // 保留 AttachReplicatedWal（harness）
  void AttachReplicatedLog(replica::ReplicatedLog *log);
  // AppendLogRecord 内部：本地序列化 -> replicated_log_->Append -> 等提交
};
```

- `ReplicatedWal` 用一个 `InProcessReplicatedLog` 适配器包一层，保持旧测试不变；
- 生产路径用 `RaftReplicatedLog`（P1 实现）；
- `LogManager::AppendLogRecord` 失败时返回 `INVALID_LSN`，调用方必须 abort。

### 0.4 测试骨架

新增：

```text
test/replica/sql_log_codec_test.cpp     # envelope 编解码/CRC/版本
test/replica/fake_replicated_log_test.cpp
test/replica/sql_replica_smoke_test.cpp
```

`FakeReplicatedLog`：可配置 leader、提交延迟、返回 `kTimeout`，用来测事务/客户端错误路径。

### P0 验收

- [ ] ADR 文档（本文件 + 一页决策记录）确认；
- [ ] 接口头文件可编译；
- [ ] `SqlLogHeader` 编解码/CRC 单测通过；
- [ ] `LogManager` 仍通过现有全部测试（未接新实现）；
- [ ] 明确错误码/重试语义。

---

## Phase 1：Leader-only SQL + Raft WAL 提交屏障（2–3 周）

### 1.1 目标

- 每个副本进程跑 `ReplicaServer`（Raft）+ BusTub 实例；
- **只有 leader 接受 SQL**；follower 只负责复制日志（先不 apply 到 SQL，或只 apply 到占位状态机）；
- 写：SQL 执行 → BusTub WAL 记录 → Raft Append → 多数派 commit → 才返回客户端；
- leader 挂后重启，已提交记录不丢（follower 暂不提供 SQL）。

### 1.2 进程形态

新增 `tools/bustub-replica/`：

```text
tools/bustub-replica/
  CMakeLists.txt
  main.cpp
```

启动顺序（必须严格）：

```text
1. 解析 --id/--port/--peers/--db-dir/--raft-data-dir/--snapshot-dir/--hard-state
2. 初始化 BusTub DiskManager/BufferPool/Catalog/TransactionManager
3. Recover BusTub 本地 WAL（如果存在）
4. 初始化 ReplicaServer（SetClusterPorts/SetWalStorage/SetSnapshotStore/SetStateMachine）
5. 若 --interactive 且本节点是 leader：启动 SQL REPL；否则只跑 Raft
6. StartRaft() / Start()
7. 等待 leader 稳定/当前任期 no-op 提交，再允许 SQL 写
```

### 1.3 `RaftReplicatedLog` 实现

文件：

```text
src/include/bustub_replica/raft_replicated_log.h
src/bustub_replica/raft_replicated_log.cpp
```

行为：

```text
Append(payload, lsn):
  1. if !server.IsLeader(): return {kNotLeader, leader_id}
  2. server.Propose(payload, lsn)  // 本地 leader 路径
     - 或通过 TcpTransport::Propose 发到 leader（同进程可直接调用）
  3. reply.success ? {kOk, index, term} : {kNotLeader/kTimeout, leader_id}

WaitCommitted(lsn):
  - 轮询/条件变量等 commit_index 覆盖该 lsn
  - 超时返回 false（客户端得到 TIMEOUT_UNKNOWN）
```

> 同一进程内，leader SQL 直接调用 `ReplicaServer::Propose` 可少一次 loopback RPC；
> follower 转发给 leader 时用 `TcpTransport::Propose`。两种路径都必须返回同样的 `AppendResult`。

### 1.4 `LogManager` 接线

`src/recovery/log_manager.cpp` 的 `AppendLogRecord` 改动：

```text
1. 序列化 LogRecord（沿用现有逻辑，得到 payload/lsn）
2. local WAL 写入（保留，用于本地恢复；P2 再决定是否降级）
3. replicated_log_->Append(payload, lsn)
4. 失败：返回 INVALID_LSN，调用方 abort
5. 成功：返回 lsn（此时多数派已持久化）
```

注意：
- 不要在持 `latch_` 时等 Raft（网络 RTT）；序列化后放锁再 Append；
- 现有 `AttachReplicatedWal` 的行为保持兼容；
- 新增 `--enable-sql-replica` 开关，默认关闭。

### 1.5 SQL 入口（P1 简化）

- `bustub-replica --interactive`：leader 上跑一个最小 SQL REPL，复用 BusTub `DBMS` 的 parse/plan/execute；
- 只支持 `INSERT/UPDATE/DELETE/SELECT` 的 autocommit；
- follower 上的 REPL 返回 `NOT_LEADER`；
- 不做客户端网络协议（P3 再做）。

### 1.6 测试

```text
SqlReplicaTest.LeaderAcceptsWrite
SqlReplicaTest.FollowerRejectsWrite
SqlReplicaTest.CommittedWriteSurvivesLeaderKill
SqlReplicaTest.UncommittedWriteNotAcked
SqlReplicaTest.AppendTimeoutReturnsUnknown
```

### P1 验收

- [ ] 3 副本启动；leader 可写、follower 返回 `NOT_LEADER`；
- [ ] 写返回成功 = Raft 多数派 commit；
- [ ] `kill -9` leader 后重启，已提交写仍在；
- [ ] 未提交/超时写不会返回成功；
- [ ] 现有复制层 143 测试全绿。

---

## Phase 2：Follower apply（表 + 索引 + catalog）（3–4 周）

### 2.1 目标

- follower 按 Raft commit 顺序 apply BusTub LogRecord；
- leader 与 follower 的表内容一致；
- 索引扫描结果一致（先采用“重建索引”，再优化成 index delta）；
- 崩溃重启后能从本地快照/WAL + Raft 日志追平。

### 2.2 SQL StateMachine

新增：

```text
src/include/bustub_replica/sql_state_machine.h
src/bustub_replica/sql_state_machine.cpp
```

实现复制层 `StateMachine` 接口：

```cpp
class SqlStateMachine : public replication::StateMachine {
 public:
  auto Apply(const replication::WalEntry &entry) -> bool override;
  auto Query(const std::string &key, std::string *value) -> bool override;  // P2 暂不支持 SQL 查询
  auto Serialize(std::vector<char> *state) -> bool override;               // P4 实现
  auto Restore(const char *data, size_t len) -> bool override;             // P4 实现
};
```

`Apply` 流程：

```text
1. 解码 SqlLogHeader；校验版本/CRC
2. 得到 BusTub LogRecord 字节
3. 若 entry.index <= last_applied_index: return true  // 幂等
4. 按记录类型调用：
   - BEGIN/COMMIT/ABORT -> 事务表/可见性
   - INSERT/UPDATE/DELETE -> TableHeap + undo/MVCC 元数据
   - NEWPAGE -> 页分配
5. last_applied_index = entry.index
6. 每批/每 N 条：可选 RebuildIndexes()
```

### 2.3 索引处理（P2 关键）

当前 `LogRecovery` 主要 redo table heap；B+Tree 索引页变更没有完整日志。

P2 先做**保守方案**：

```text
apply 完一批记录后：
  for each table in catalog:
    for each index in table.indexes:
      index->RebuildFromTable(table_heap)
```

- 正确性优先，性能后置；
- 测试：`SELECT ... WHERE indexed_col` 必须与 leader 一致；
- P2.x 再引入 `IndexLogRecord`（index oid/key/RID）做增量维护，避免全量重建。

### 2.4 Commit 语义

`TransactionManager::Commit` 要改成：

```text
1. 写 COMMIT LogRecord（经 LogManager -> Raft）
2. WaitCommitted(commit_lsn)
3. 成功才更新 last_commit_ts_ / 返回 true
4. 失败返回 false（客户端得到 UNKNOWN，可重试）
```

- `commit_ts` 用 **Raft commit index/日志顺序**派生，不能各副本各自用 wall clock；
- follower apply COMMIT 时用同一 `commit_ts`/顺序，保证 MVCC 可见性一致；
- 失败的 txn 写 ABORT 记录，副本按序回滚。

### 2.5 Leader 不重复 apply

- leader 的 SQL 执行器已经把改动写入本地表（P1 行为）；
- `SqlStateMachine::Apply` 在 leader 上对 `origin == self` 的记录只推进 `last_applied_index`，不重复改表；
- 记录 envelope 增加 `origin_node` / `leader_epoch`，或由本地 `lsn` 判断；
- 老 leader 降级后，若本地 `last_applied_lsn` 落后，按日志补 apply（Phase 3）。

### 2.6 测试

```text
SqlReplicaTest.FollowerTableMatchesLeader
SqlReplicaTest.FollowerIndexScanMatchesLeader
SqlReplicaTest.ApplyIsIdempotent
SqlReplicaTest.CrashDuringApplyCatchesUp
SqlReplicaTest.AbortLogRollsBack
```

### P2 验收

- [ ] 相同 SQL 序列后，leader/follower 表内容逐行一致；
- [ ] 索引扫描结果一致（含唯一键/范围扫描）；
- [ ] 重复 apply 不产生重复行；
- [ ] follower 崩溃重启后能追平；
- [ ] 现有 CI 全绿 + 新增 SQL 复制测试通过。

---

## Phase 3：切主、客户端重试、Leader 读（2–3 周）

### 3.1 目标

- leader 挂/网络分区后，新 leader 自动选出；
- SQL 客户端识别 `NOT_LEADER`，重连新 leader；
- 未提交事务 abort/不复活；
- 重试幂等，不产生双写；
- SELECT 走 ReadIndex 后读，保证 read-your-writes。

### 3.2 服务端角色管理

`SqlReplica` 新增角色轮询/回调：

```text
每 50ms:
  role = server.GetRole()
  leader_id = server.LeaderId()
  if role == LEADER:
    wait CurrentTermCommitted()
    wait last_applied >= commit_index
    set sql_writable = true
  else:
    set sql_writable = false
    abort local active txns
    (若刚降级) 继续 apply committed entries
```

- 只有 `sql_writable=true` 才接受写；
- leader 刚当选时，先提交 no-op、apply 到 commit，再接受 SQL。

### 3.3 客户端路由/重试

新增：

```text
tools/bustub-sql-client/    # 或扩展 bustub-shell
```

协议建议：长度前缀 JSON/二进制（复用 TcpTransport 的帧格式也可以）：

```text
Request:  {type: QUERY|BEGIN|COMMIT|ABORT, request_id, txn_id, sql}
Response: {status: OK|NOT_LEADER|TIMEOUT_UNKNOWN|ABORTED, leader_hint, rows, error}
```

客户端逻辑：

```text
loop:
  send to current endpoint
  if NOT_LEADER: update leader_hint; retry
  if TIMEOUT_UNKNOWN: 用 request_id/txn_id 查询结果（或按幂等重试）
  if OK: done
```

### 3.4 事务/幂等

- 客户端生成唯一 `request_id`/`txn_id`；
- leader 维护最近请求结果表（可放状态机/内存+快照）；
- 同一 `request_id` 重复提交返回第一次结果；
- leader 切换后，新 leader 根据日志判断事务是否提交；
- 未提交事务：新 leader 不复活，客户端收到 `ABORTED` 或 `UNKNOWN`。

### 3.5 ReadIndex 读

- SQL SELECT 前调用 `server.Query`/ReadIndex，拿 `read_index`；
- 等 `last_applied >= read_index`；
- 再用 BusTub MVCC `read_ts` 执行查询；
- P3 不做 follower read（P4/5 再开）。

### 3.6 测试

```text
SqlFailoverTest.KillLeaderThenRetry
SqlFailoverTest.NoDuplicateOnRetry
SqlFailoverTest.UncommittedTxnAborted
SqlFailoverTest.OldLeaderStopsServing
SqlReadTest.ReadAfterWrite
SqlReadTest.PartitionedMinorityRejectsWrite
```

### P3 验收

- [ ] kill leader 后客户端自动重试成功；
- [ ] 同一请求重试不产生双写；
- [ ] 未提交事务不复活；
- [ ] 旧 leader 分区后不再接受写/读；
- [ ] 读能看到已提交写（read-your-writes）。

---

## Phase 4：整库快照 + InstallSnapshot + WAL GC（2–3 周）

### 4.1 目标

- 新副本从空目录装快照，追平后查询结果一致；
- 快照包含 catalog/表页/索引文件/事务状态；
- 快照中崩溃不产生半代状态；
- 快照后 WAL 可 GC；
- 可备份/恢复。

### 4.2 SQL 快照格式

建议快照目录：

```text
snap-<applied_index>/
  MANIFEST.json          # version, applied_index, last_term, catalog_version, file list/crc
  db/                    # BusTub 数据目录（catalog/table heap/index 文件）
  txn/                   # 必要的事务/undo 状态（如果无法从 db 重建）
```

MANIFEST 字段：

```json
{
  "version": 1,
  "applied_index": 12345,
  "last_term": 7,
  "catalog_version": 3,
  "files": [{"path": "db/catalog.db", "bytes": 123, "crc32": "..."}]
}
```

### 4.3 拍快照流程

```text
TakeSqlSnapshot():
  1. 获取 checkpoint 锁（暂停新事务/等待活跃事务结束或做一致性屏障）
  2. ForceFlush BusTub WAL
  3. Flush 所有 BufferPool 脏页
  4. 记录 applied_index / last_term / catalog_version
  5. copy db 目录 -> snap-<idx>.tmp/db
  6. 生成 MANIFEST（文件列表+CRC）
  7. tmp -> fsync -> rename -> 父目录 fsync
  8. 通知 Raft：本代快照可用（SqlStateMachine::Serialize 或自定义 SnapshotStore）
  9. 之后才能 CompactWal/GC 旧快照
```

### 4.4 InstallSnapshot

```text
leader 发送 snap-<idx> 分块 -> follower
follower:
  1. 暂停 apply（apply_latch_）
  2. 写 .part 暂存 + CRC
  3. 校验 MANIFEST
  4. 原子替换 db 目录
  5. 恢复 BusTub (open db)
  6. last_applied = snapshot.applied_index
  7. 继续 apply 后续日志
```

### 4.5 与现有 Raft 快照对接

两种方式：

1. **复用 `StateMachine::Serialize/Restore`**：`Serialize` 返回 zip/tar 的整库字节；`SnapshotStore` 存字节；
   - 简单，但大库内存压力大；
2. **自定义 SQL SnapshotStore**：Raft 快照只存 `applied_index` 元数据，真实数据目录独立管理；
   - 适合大库，但要自己处理安装/引用计数。

P4 建议先做方式 1（MVP），限制库大小；P5 再做流式/独立快照。

### 4.6 测试

```text
SqlSnapshotTest.NewReplicaBootstrapFromSnapshot
SqlSnapshotTest.SnapshotDuringWriteNoTornState
SqlSnapshotTest.InstallSnapshotThenCatchUp
SqlSnapshotTest.WalGcAfterSnapshot
SqlBackupTest.BackupRestoreSqlDatabase
```

### P4 验收

- [ ] 空目录新副本装快照后查询 = leader；
- [ ] 快照期间 kill 不产生半代快照（tmp 不发布）；
- [ ] 装快照后继续追平；
- [ ] 快照后旧 WAL 可回收；
- [ ] 备份/恢复脚本可恢复 SQL 库；
- [ ] 所有新测试 + 现有 CI 全绿。

---

## 1. 代码改动清单（按文件）

| 文件/目录 | Phase | 改动 |
|---|---|---|
| `src/include/bustub_replica/replicated_log.h` | P0 | 新接口 |
| `src/include/bustub_replica/sql_log.h` | P0 | envelope 编解码 |
| `src/bustub_replica/sql_log.cpp` | P0 | CRC/序列化 |
| `src/include/recovery/log_manager.h` | P0/P1 | `AttachReplicatedLog`；失败返回 INVALID_LSN |
| `src/recovery/log_manager.cpp` | P1 | 序列化后放锁 Append/Wait |
| `src/include/concurrency/transaction_manager.h` | P2 | commit 等多数派；commit_ts 由日志顺序派生 |
| `src/concurrency/transaction_manager.cpp` | P2 | COMMIT 记录 + WaitCommitted |
| `src/recovery/log_recovery.cpp` | P2 | follower apply 复用/扩展 redo |
| `src/bustub_replica/raft_replicated_log.{h,cpp}` | P1 | 网络/本地 Raft 适配 |
| `src/bustub_replica/sql_state_machine.{h,cpp}` | P2 | Apply/索引重建 |
| `src/bustub_replica/sql_replica.{h,cpp}` | P1–P3 | 进程生命周期/角色/SQL 入口 |
| `src/bustub_replica/sql_snapshot.{h,cpp}` | P4 | 整库快照/安装 |
| `tools/bustub-replica/{main.cpp,CMakeLists.txt}` | P1 | 可执行进程 |
| `tools/bustub-sql-client/` | P3 | 客户端/路由/重试 |
| `test/replica/*` | P0–P4 | 新测试 |
| `scripts/linux/ci.sh` | P1+ | 新目标/新测试阶段 |
| `docs/架构设计-BusTub与复制层融合方案.md` | P0 | 设计基线 |

---

## 2. 每阶段的风险与回退

| Phase | 风险 | 回退 |
|---|---|---|
| P0 | 语义没定清，后面返工 | 先评审 ADR；接口先 fake 实现 |
| P1 | 双 WAL 顺序/锁竞争 | 本地 WAL 保留但只做恢复缓存；写路径只等 Raft |
| P2 | 索引不一致/重复 apply | 先全量重建索引；apply 幂等测试；必要时暂停 follower 读 |
| P3 | 切主后重复写/事务复活 | request_id 去重；未提交事务强制 abort；先 autocommit |
| P4 | 快照半代/大库内存 | tmp+rename；先限制库大小；P5 流式 |

**Feature flag**：`--enable-sql-replica` 默认关闭；现有 `replicationd`、`replication-demo`、143 测试不受影响。

---

## 3. 每个 Phase 的“完成定义”（DoD）

- 代码合并 + 单元/集成测试；
- `scripts/linux/ci.sh --quick` 全绿；
- 全量 CI（含 ASan/TSan/UBSan）全绿；
- 文档更新（本方案、指标、故障注入、边界）；
- 性能/正确性证据（不是“测试通过”四个字）：
  - P1：kill 后数据不丢的日志/报告；
  - P2：leader/follower 表与索引对比结果；
  - P3：切主/重试时间线；
  - P4：快照/恢复/GC 报告。

---

## 4. 最小可交付 MVP（如果时间不够）

按 P0 → P1 → P2 做，暂时跳过 P3/P4：

- leader-only SQL + Raft 多数派提交；
- follower apply 表/索引；
- 手动切主（stop old leader → start new leader）；
- 客户端手动重连；
- 快照只做停进程复制目录。

这样仍能诚实讲：

> “我把 BusTub 的 SQL 写路径接到 Raft WAL，写等多数派；follower 按序 apply 表和索引；
> 读走 leader；切主/快照是手工流程。自动选举、客户端重试、整库在线快照还在做。”

---

## 5. 不建议的顺序（反例）

- ❌ 先做客户端/UI，日志/apply 还没通；
- ❌ 先做 follower read，索引还不一致；
- ❌ 先做自动快照，apply 语义还没定；
- ❌ 同时改 BusTub WAL 和 Raft WAL 两套格式；
- ❌ 把 SQL 文本直接当 Raft payload（优化器/执行器不确定性）；
- ❌ 宣称“完美”但只做了 3 副本日志复制。

---

## 6. 一句话总结

> Phase 0 定“提交点/日志格式/错误码”；Phase 1 把 SQL 写路径接到 Raft WAL 并等多数派；
> Phase 2 让 follower 按序 apply 表/索引/catalog；Phase 3 做切主、客户端重试、ReadIndex 读；
> Phase 4 做整库快照/InstallSnapshot/WAL GC。
> 每阶段都以“可验证的失败场景”收尾，不要跳过 P1 直接堆功能。
