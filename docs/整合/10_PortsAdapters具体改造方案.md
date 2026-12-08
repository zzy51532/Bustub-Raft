# Ports & Adapters + Facade + Factory/Builder 具体改造方案

> 目标：把当前 **God Object `ReplicaServer`** 拆成可测试的 Ports & Adapters 结构，
> 但 **Raft 选举/复制/commit/ReadIndex 的显式逻辑不动**。
> 本文是实施方案，不直接改代码；修改前的完整清单见
> [`08_项目修改清单_Step1-3.md`](08_项目修改清单_Step1-3.md)，
> 总体分析见 [`09_系统总体框架与设计模式改造分析.md`](09_系统总体框架与设计模式改造分析.md)。

---

## 0. 改造原则

1. **行为不变优先**：wire/disk 格式、Raft 算法、快照格式不变。
2. **先拆 Facade，再加 Port**：不是先定义一堆接口再找实现。
3. **Raft 算法保持显式**：
   - 角色用 `enum Role` + `switch/if`；
   - term/vote/commit 不变量留在 `RaftNode` 内部；
   - 不引入 State 模式、不把每步选举虚函数化。
4. **旧 API 保留一个版本**：`ReplicaServer` 作为 compatibility facade 转发，测试/工具不立即改。
5. **每个 Phase 独立可回滚**：先移动实现，不改逻辑；每步跑 171 用例 + 全量 CI。

---

## 1. 当前依赖 vs 目标依赖

### 1.1 当前

```text
tools/bustub-replica/main.cpp
  ├─ 直接 new ReplicaServer
  ├─ new SqlCommandStateMachine
  ├─ 设置 20+ setter
  ├─ 手写 SQL handler（session/txn/propose）
  └─ 直接注册 metrics

ReplicaServer
  ├─ Raft 角色/选举/复制/commit/read
  ├─ WAL/HardState
  ├─ Snapshot（take/send/install）
  ├─ SQL handler 回调
  ├─ 连接/线程/worker
  └─ metrics

TcpTransport
  ├─ wire codec
  ├─ outbound RPC
  └─ fault injection

SqlCommandStateMachine
  ├─ SQL command apply
  ├─ BusTubInstance 公共成员
  ├─ session/txn/去重/fence
  └─ 物理/文件快照
```

### 1.2 目标

```text
ReplicaApp (composition root, main.cpp 只做参数/启动)
  ├─ ReplicaConfig / ReplicaBuilder
  ├─ RaftNode
  │    ├─ RaftLog (LogStore + WalStorage)
  │    ├─ PeerTransport (Port)
  │    ├─ HardStateStore (Port)
  │    └─ SnapshotInstaller (Port)
  ├─ SnapshotService
  │    ├─ StateMachine (Port)
  │    └─ SnapshotBackend (Port: Local / ObjectStore)
  ├─ SqlReplicaService
  │    ├─ SqlCommandCodec
  │    ├─ SessionRegistry
  │    └─ SqlCommandStateMachine
  └─ Metrics/EventSink (可选 Observer)
```

---

## 2. Port 定义

### 2.1 `PeerTransport`

> **接口隔离（ISP）**：过渡期可以先用一个聚合 `PeerTransport`；最终拆成两个窄接口：
> `RaftTransport`（AppendEntries/Vote/InstallSnapshot/Status）与
> `ClientTransport`（Propose/Query/SqlQuery/TakeSnapshot/SetPeerFaults）。
> Raft 核心只依赖 `RaftTransport`，`SqlReplicaService` 只依赖 `ClientTransport`。


把 `TcpTransport` 的 outbound RPC 抽象出来；inbound server 仍由 `ReplicaApp`/`RaftNode` 的 server loop 调 `RaftNode`。

```cpp
// src/include/replication/peer_transport.h
class PeerTransport {
 public:
  virtual ~PeerTransport() = default;

  virtual auto SendAppendEntries(int peer, const AppendEntriesRequest &,
                                 AppendEntriesReply *) -> bool = 0;
  virtual auto RequestVote(int peer, const RequestVoteRequest &,
                           RequestVoteReply *) -> bool = 0;
  virtual auto InstallSnapshotChunk(int peer, const SnapshotChunkRequest &,
                                    SnapshotChunkReply *) -> bool = 0;
  virtual auto QueryStatus(int peer, int *log_size, int *commit_index) -> bool = 0;
  virtual auto QueryStats(int peer, ReplicaStats *stats) -> bool = 0;

  virtual auto Propose(int peer, const std::string &payload, lsn_t lsn,
                       ProposeReply *) -> bool = 0;
  virtual auto Query(int peer, const QueryRequest &, QueryReply *) -> bool = 0;
  virtual auto SqlQuery(int peer, const SqlRequest &, SqlReply *) -> bool = 0;
  virtual auto TakeSnapshot(int peer, TakeSnapshotReply *) -> bool = 0;
  virtual auto SetPeerFaults(int peer, const PeerFaultsRequest &,
                             PeerFaultsReply *) -> bool = 0;
};
```

实现：

| 实现 | 用途 |
|---|---|
| `TcpPeerTransport` | 生产；内部持有现有 `TcpTransport` |
| `InMemoryPeerTransport` | 单测；直接连接 `RaftNode`/fake |
| `FaultyPeerTransport` | Proxy/Decorator：partition/drop/delay |
| `MetricsPeerTransport` | Decorator：RPC 次数/延迟 |
| `AuthPeerTransport` | Decorator：token 握手 |

**注意**：`TcpTransport` 保留为 wire 客户端；`TcpPeerTransport` 只是它的 interface 适配器，不复制协议代码。

### 2.2 `HardStateStore`

```cpp
class HardStateStore {
 public:
  virtual ~HardStateStore() = default;
  virtual auto Load(HardState *out, std::string *error) -> bool = 0;
  virtual auto Save(const HardState &state, std::string *error) -> bool = 0;
};
```

实现：

- `FileHardStateStore`（现有 `HardState` 逻辑）；
- `MemoryHardStateStore`（测试）。

### 2.3 `StateMachine`

现有接口保留：

```cpp
class StateMachine {
  virtual void Apply(const WalEntry &) = 0;
  virtual auto Serialize(std::vector<char> *) -> bool = 0;
  virtual auto Restore(const char *, std::size_t) -> bool = 0;
  virtual auto SerializeToFile(const std::string &) -> bool;
  virtual auto RestoreFromFile(const std::string &) -> bool;
  virtual void Reset() = 0;
  virtual auto Query(...) -> bool;
};
```

**不再把 BusTub 类型放进接口**；SQL 状态机只依赖 `StorageEngine`。

### 2.4 `StorageEngine`

这是 BusTub Adapter 的核心 Port：

```cpp
// src/include/bustub_replica/storage_engine.h
struct SqlExecResult {
  bool ok{false};
  std::string output;
};

class StorageEngine {
 public:
  virtual ~StorageEngine() = default;

  virtual auto ExecuteLocal(const std::string &sql) -> SqlExecResult = 0;
  virtual auto ExecuteInTxn(const std::string &txn_id, const std::string &sql) -> SqlExecResult = 0;

  virtual auto BeginTxn(const std::string &txn_id, timestamp_t read_ts) -> bool = 0;
  virtual auto CommitTxn(const std::string &txn_id, timestamp_t commit_ts) -> bool = 0;
  virtual auto AbortTxn(const std::string &txn_id) -> void = 0;

  virtual auto SerializeToFile(const std::string &path) -> bool = 0;
  virtual auto RestoreFromFile(const std::string &path) -> bool = 0;

  virtual void Reset() = 0;
  virtual auto DbPath() const -> const std::string & = 0;
};
```

实现：

| 实现 | 说明 |
|---|---|
| `BusTubStorageEngine` | 包 `unique_ptr<BusTubInstance>`；catalog/table heap/index 逻辑全在这里 |
| `FakeStorageEngine` | 测试：内存 map + 可注入失败 |
| `LoggingStorageEngine` | Decorator：记录 SQL/事务耗时 |

`SqlCommandStateMachine` 只保留：

```text
SqlCommand Decode
request 去重
txn/session 状态
fence
completed txn
调用 StorageEngine
```

物理快照/索引/catalog/commit_ts 恢复移到 `BusTubStorageEngine`。

### 2.5 `SnapshotBackend`

```cpp
class SnapshotBackend {
 public:
  virtual ~SnapshotBackend() = default;
  virtual auto SaveFromFile(int index, int term, const std::string &path,
                            std::string *error) -> bool = 0;
  virtual auto LatestStatePath(int *index, int *term, std::string *path,
                               std::string *error) const -> bool = 0;
};
```

实现：

- `LocalSnapshotBackend`（现有 `SnapshotStore` 适配）；
- `ObjectStoreSnapshotBackend`（S3/OSS/local object store）；
- `MemorySnapshotBackend`（测试）。

### 2.6 `ObjectStore`（可选，PITR 用）

```cpp
class ObjectStore {
 public:
  virtual ~ObjectStore() = default;
  virtual auto PutFile(const std::string &local, const std::string &key,
                       std::string *error) -> bool = 0;
  virtual auto GetFile(const std::string &key, const std::string &local,
                       std::string *error) -> bool = 0;
};
```

实现：

- `LocalObjectStore`：本地 content-addressed 目录；
- `S3ObjectStore`：需要 SDK/凭据；没有就明确不支持；
- `RcloneObjectStore`：调外部 CLI（过渡方案，不是最终形态）。

---

## 3. Facade 拆分

### 3.1 `RaftNode`

职责：

- 角色/term/vote；
- 选举/PreVote/CheckQuorum；
- 日志 append/next/match；
- commit/apply；
- ReadIndex/lease；
- 调用 `PeerTransport` 发 RPC；
- 调用 `StateMachine::Apply`；
- 调用 `SnapshotInstaller` 安装快照。

不负责：

- SQL 命令格式；
- BusTub 执行；
- 快照文件编码。

接口草图：

```cpp
class RaftNode {
 public:
  RaftNode(RaftConfig config, PeerTransport *transport,
           WalStorage *wal, HardStateStore *hard_state,
           StateMachine *state_machine, SnapshotInstaller *snapshot);

  auto Start() -> bool;
  void Stop();

  auto Propose(const std::string &payload, lsn_t lsn) -> ProposeReply;
  auto Query(const QueryRequest &request) -> QueryReply;

  // inbound RPC
  auto Vote(const RequestVoteRequest &) -> RequestVoteReply;
  auto AppendEntries(const AppendEntriesRequest &) -> AppendEntriesReply;
  auto InstallSnapshotChunk(const SnapshotChunkRequest &) -> SnapshotChunkReply;

  auto LastApplied() -> int;
  auto CurrentTermCommitted() -> bool;
  auto SnapshotIndex() -> int;
};
```

实现移动：

- 从 `tcp_transport.cpp` 抽取：
  - `RaftLoop/StartElection/ReplicateOnce/AdvanceCommitLocked/MajorityIndexLocked`
  - `Propose/Query/Vote/Apply/ApplyCommitted`
  - `PersistHardStateLocked`
  - `next_index_/match_index_/last_ack_/role_/commit_index_/...`
- **算法代码逐行搬**，不改 if/switch 顺序；
- 原 `ReplicaServer` 保留同名方法，转发到 `raft_node_`。

### 3.2 `SnapshotService`

职责：

- `TakeSnapshot`；
- `SendSnapshotToPeer`；
- `InstallSnapshotChunk` 的落盘/安装部分；
- 调用 `StateMachine::SerializeToFile/RestoreFromFile`；
- 调用 `SnapshotBackend`。

不负责：

- 选举/commit；
- SQL 执行。

接口草图：

```cpp
class SnapshotService {
 public:
  SnapshotService(StateMachine *sm, SnapshotBackend *backend,
                  PeerTransport *transport, SnapshotConfig config);

  auto TakeSnapshot(int last_applied, int term) -> SnapshotResult;
  auto SendToPeer(int peer) -> bool;
  auto InstallChunk(const SnapshotChunkRequest &) -> SnapshotChunkReply;

  auto Index() const -> int;
  auto Bytes() const -> std::uint64_t;
};
```

需要 `RaftNode` 提供的回调：

```cpp
struct SnapshotContext {
  std::function<int()> last_applied;
  std::function<int(int)> term_at;
  std::function<bool(int)> compact_log;
  std::function<void(int)> reset_log_to_base;
};
```

### 3.3 `SqlReplicaService`

职责：

- 解析 `SqlRequest`；
- read policy/leader/follower 校验；
- BEGIN/DML/COMMIT/ABORT；
- session 校验；
- `Propose` + `ExecuteLeaderSql`；
- txn status 查询；
- metrics（SQL 维度）。

从 `tools/bustub-replica/main.cpp` 的 lambda 抽取。

接口草图：

```cpp
class SqlReplicaService {
 public:
  SqlReplicaService(RaftNode *raft, SqlCommandStateMachine *sm,
                    StorageEngine *storage, SqlReplicaConfig config);
  auto Handle(const SqlRequest &request) -> SqlReply;
};
```

`main.cpp` 只保留：

```cpp
auto app = ReplicaApp::Create(config);
app->Start();
```

### 3.4 `ReplicaApp` / `ReplicaServer` compatibility facade

```cpp
class ReplicaApp {
 public:
  static auto Create(const ReplicaConfig &config, std::string *error)
      -> std::unique_ptr<ReplicaApp>;

  auto Start() -> bool;
  void Stop();

  auto Raft() -> RaftNode *;
  auto Sql() -> SqlReplicaService *;
  auto Snapshots() -> SnapshotService *;
};
```

`ReplicaServer` 保留：

- 旧构造 `ReplicaServer(int id, int port)`；
- 旧 `Set*` setter；
- 旧 `Propose/Query/HandleSql/TakeSnapshot/...`。

内部改为：

```cpp
class ReplicaServer {
  std::unique_ptr<ReplicaApp> app_;
};
```

这样现有工具/测试不需要一次性迁移。

---

## 4. Factory/Builder

### 4.1 Config

```cpp
struct ReplicaConfig {
  int id;
  int port;
  std::string bind_address{"127.0.0.1"};
  std::vector<int> peer_ports;
  std::vector<std::string> peer_hosts;

  std::string db_path;
  std::string wal_dir;
  std::string snapshot_dir;
  std::string hard_state_path;
  std::string archive_dir;
  std::string object_store_uri;

  int heartbeat_ms{50};
  int election_timeout_ms{300};
  int snapshot_chunk_budget{8};
  bool lease_read{false};
  bool fault_injection{false};
  std::string auth_token;
};
```

### 4.2 Builder

```cpp
class ReplicaBuilder {
 public:
  auto WithId(int) -> ReplicaBuilder &;
  auto WithPort(int) -> ReplicaBuilder &;
  auto WithPeers(std::vector<int>) -> ReplicaBuilder &;
  auto WithDbPath(std::string) -> ReplicaBuilder &;
  ...
  auto Build(std::string *error) -> std::unique_ptr<ReplicaApp>;
};
```

规则：

- `Build()` 一次性完成所有依赖校验；
- 不允许“构造后漏 setter”的半初始化状态；
- 测试/嵌入式/生产三种 assembly 复用。

### 4.3 Factory

```cpp
class ReplicaFactory {
 public:
  static auto MakeStateMachine(const ReplicaConfig &) -> std::unique_ptr<StateMachine>;
  static auto MakeSnapshotBackend(const ReplicaConfig &) -> std::unique_ptr<SnapshotBackend>;
  static auto MakeTransport(const ReplicaConfig &) -> std::unique_ptr<PeerTransport>;
  static auto MakeStorage(const ReplicaConfig &) -> std::unique_ptr<StorageEngine>;
};
```

---

## 5. 分阶段落地（具体文件/步骤）

### Phase 0：基线与 golden（1–2 天）

**文件**：

- 新增 `test/replica/architecture_golden_test.cpp`（或复用现有测试）
- 不修改生产代码。

**步骤**：

1. 固定当前 171 用例基线；
2. 保存：
   - `SqlCommand` v2/v3 编码 hex；
   - `SQP3/SQP4` 快照头部 hex；
   - WAL segment header/record hex；
   - `CURRENT` manifest 文本。
3. 增加“兼容性测试”：旧 v2 命令 decode、旧 `SQLS` fallback。

**验收**：`ci.sh --quick` PASS；golden 文件可 diff。

### Phase 1：抽 `SqlReplicaService`（2–3 天，✅ 已完成）

**新增**：

```text
src/include/bustub_replica/sql_replica_service.h
src/bustub_replica/sql_replica_service.cpp
test/replica/sql_replica_service_test.cpp
```

**步骤**：

1. 把 `tools/bustub-replica/main.cpp` 的 SQL handler 整体搬到 `SqlReplicaService::Handle`；
2. `main.cpp` 只构造 service 并注册 `server.SetSqlHandler`；
3. `SqlReplicaService` 依赖原始 `ReplicaServer`（先用窄接口 `SqlProposer`）；
4. 行为/错误码/日志/metrics 完全保持一致。

**执行记录**：
- 新增 `sql_replica_service.h/.cpp`；
- `main.cpp` 的 SQL handler/metrics 抽取到 service，`SetSqlHandler` 只剩一行转发；
- 新增 `test/replica/sql_replica_service_test.cpp`（2 个用例）；
- 交互式单节点 DDL/INSERT/SELECT 通过，quick CI PASS。

**验收**：交互式事务脚本、SQL 测试、quick CI。

### Phase 2：抽 `StorageEngine` Adapter（4–6 天）

**新增**：

```text
src/include/bustub_replica/storage_engine.h
src/include/bustub_replica/bus_tub_storage_engine.h
src/bustub_replica/bus_tub_storage_engine.cpp
test/replica/fake_storage_engine.h
```

**步骤**：

1. `BusTubStorageEngine` 持有 `unique_ptr<BusTubInstance>`；
2. 把 `SqlCommandStateMachine` 中：
   - `RecreateDbLocked`
   - `ExecuteLocked`
   - `BeginTxnLocked/CommitTxnLocked/AbortTxnLocked`
   - `SerializeToFile/RestoreFromFile` 的 BusTub/catalog/index 部分
   - `last_commit_ts` 恢复
   搬到 `BusTubStorageEngine`；
3. `SqlCommandStateMachine` 只保留：
   - `SqlCommand` decode；
   - `request_id` 去重；
   - `sessions_/completed_txns_`；
   - `fence`；
   - 调用 `StorageEngine`；
4. `SqlCommandStateMachine` 删除对 `catalog/table_heap/index` 的直接 include；
5. 用 `FakeStorageEngine` 写纯状态机单测。

**执行记录**：
- 新增 `storage_engine.h`（Port）；
- 新增 `bus_tub_storage_engine.h/.cpp`（执行/事务/物理快照 Adapter）；
- `SqlCommandStateMachine` 的执行、事务、`BuildSqlDump`、物理快照（SQP3/SQP4）全部移入 Adapter；
- state machine 只保留 command 去重/session/completed/fence/快照元数据（SQP5）；
- 新 SQP5 快照格式：metadata + engine `DAT1`（catalog + raw DB）；文件流式保留；
- `sql_state_machine.cpp` 从 912 行降到 697 行，不再 include catalog/table_heap/index/checkpoint；
- `sql_state_machine_test` 16 个、`sql_replica_service_test` 2 个通过；全量 CI PASS。

**验收**：

- 物理/流式快照测试通过；
- index root 恢复通过；
- `sql_state_machine.cpp` 不再 include catalog/table_heap/index；
- state machine 只依赖 `StorageEngine`。

> 兼容边界：新快照是 `SQP5`；旧 `SQP3/SQP4` 物理快照不再直接 Restore，`SQLS v2` 逻辑 dump fallback 仍保留。需要旧物理快照时，后续在 Adapter 加 `RestoreLegacy` 分支。

### Phase 3：抽 `PeerTransport`（3–5 天，✅ 完成）

**新增**：

```text
src/include/replication/peer_transport.h
src/include/replication/tcp_peer_transport.h
src/replication/tcp_peer_transport.cpp
src/include/replication/in_memory_peer_transport.h
src/replication/in_memory_peer_transport.cpp
src/include/replication/faulty_peer_transport.h
src/replication/faulty_peer_transport.cpp
```

**步骤**：

1. 定义 outbound interface（见 §2.1）；
2. `TcpPeerTransport` 包现有 `TcpTransport`，只做转发；
3. `ReplicaServer`/`RaftNode` 从 `TcpTransport*` 改为 `PeerTransport*`；
4. 故障注入迁移到 `FaultyPeerTransport`；
5. `TcpTransport` 保留为 wire 实现，不直接暴露给 Raft。

**执行记录**：
- 新增 `raft_transport.h` / `client_transport.h` / `rpc_metrics.h`；
- 新增 `in_memory_raft_transport.h`、`faulty_raft_transport.h`；
- `TcpTransport` 实现 `RaftTransport` + `RpcMetricsPort`；
- `ReplicaServer::transport_` 改为 `RaftTransport*`，RPC 指标走 `RpcMetricsPort`，不再 dynamic_cast；
- `ReplicatedWal` 改为 `RaftTransport*`，保留 `SetTcpTransport` 兼容包装；
- `bustub-replica` 使用 `FaultyRaftTransport` 包装 `TcpTransport`；
- `bustub-sql-client`/`raftctl` 改为依赖 `ClientTransport`；
- 新增 `transport_port_test` 4 个用例；全量 CI PASS。

**验收**：`tcp_robustness_test`/`multi_node_test` 仍过；InMemory/Faulty/client Port 均已落地。

### Phase 4：抽 `RaftNode`（5–8 天，最关键）

**新增**：

```text
src/include/replication/raft_node.h
src/replication/raft_node.cpp
src/include/replication/snapshot_service.h
src/replication/snapshot_service.cpp
```

**步骤**：

1. 先移动“纯函数/小方法”：
   - `ResetElectionDeadlineLocked`
   - `MajorityIndexLocked`
   - `AdvanceCommitLocked`
   - `PersistHardStateLocked`
2. 再移动 `RaftLoop/StartElection/ReplicateOnce`；
3. 再移动 `Propose/Query/Vote/Apply/ApplyCommitted`；
4. 最后移动 snapshot take/send/install 到 `SnapshotService`；
5. `ReplicaServer` 保留同名方法，内部 `raft_node_->...`；
6. **禁止顺手改算法**；diff 只允许移动 + 参数传递。

**验收**：

- 全量 CI：171 用例、ASan/TSan/UBSan/Valgrind；
- `ReplicaServer` 行数下降 ≥50%；
- wire 字节 golden 不变；
- TSan 0。

### Phase 5：`ReplicaConfig` + Builder（2–3 天）

**新增**：

```text
src/include/replication/replica_config.h
src/include/replication/replica_builder.h
src/replication/replica_builder.cpp
src/include/replication/replica_app.h
src/replication/replica_app.cpp
```

**步骤**：

1. 把 `main.cpp` 参数解析 → `ReplicaConfig`；
2. `ReplicaBuilder::Build()` 创建所有组件；
3. `ReplicaServer` 旧 setter 内部转发到 app（兼容一个版本）；
4. 新测试用 builder 构建 3 节点，不再手工 set 20 个字段。

**验收**：单节点/三节点脚本行为不变；启动错误在 Build 阶段报出。

### Phase 6：对象存储 Port（3–5 天）

**新增**：

```text
src/include/replication/object_store.h
src/include/replication/local_object_store.h
src/replication/local_object_store.cpp
src/include/replication/object_store_snapshot_backend.h
src/replication/object_store_snapshot_backend.cpp
```

**步骤**：

1. `SnapshotBackend` 接口抽自 `SnapshotStore`；
2. `LocalSnapshotBackend` 包现有行为；
3. `ObjectStoreSnapshotBackend` 把 `state.bin`/WAL segment 上传；
4. PITR 脚本改为从 object store 拉；
5. 无 SDK 时 `S3ObjectStore` 明确返回“不支持”，不伪造。

**验收**：本地对象存储目录端到端恢复；真实 S3 只在有 SDK/凭据时启用。

---

## 6. 每个 Phase 的测试矩阵

| Phase | 必跑 |
|---|---|
| 0 | golden diff、v2 decode、`SQLS` fallback |
| 1 | SQL 交互脚本、19 SQL 测试、quick CI |
| 2 | 物理/流式快照、index root、`FakeStorageEngine` 单测 |
| 3 | `tcp_robustness`、`multi_node`、`InMemoryPeerTransport` |
| 4 | 171 用例、ASan/TSan/UBSan/Valgrind、wire golden |
| 5 | 单节点/3 节点启动、配置错误测试 |
| 6 | local object store 端到端、PITR 截断/恢复 |

---

## 7. 兼容性策略

1. **wire/disk 不变**：
   - `SqlCommand` v2/v3 decode 保留；
   - `SQP3/SQP4` 格式不变；
   - WAL segment/record 格式不变；
   - `CURRENT` manifest 不变。

2. **旧 API 保留**：
   - `ReplicaServer` 旧构造/Setter/方法至少保留一个版本；
   - 测试可以逐步迁移，不要求一次性改完。

3. **旧状态机保留**：
   - `LogPrefixStateMachine`/`KvStateMachine` 继续工作；
   - `StateMachine` 文件接口默认 false，旧实现不需要改。

4. **回滚**：
   - 每个 Phase 独立 commit；
   - 出问题直接回退该 Phase，不影响其它服务。

---

## 8. 风险与对策

| 风险 | 对策 |
|---|---|
| 拆 `RaftNode` 改坏锁顺序 | 先移动不改逻辑；TSan + 故障矩阵；锁所有权表 |
| `SnapshotService` 与 `RaftNode` 循环依赖 | 用 `SnapshotContext` 回调/接口，SnapshotService 不反向持有 RaftNode |
| `ReplicaServer` 旧 API 泄漏 | 旧方法只做转发，不新增逻辑 |
| `StorageEngine` 接口过大 | 按“SQL 执行/事务/快照”三组方法，必要时拆 `SqlExecutor`/`CheckpointStore` |
| `PeerTransport` 抽象漏掉 SQL | `SqlQuery` 可以放 `ClientTransport`，Raft 只用 `RaftTransport` |
| 对象存储无 SDK | `LocalObjectStore` 先落地；S3 明确 unsupported |
| 测试仍依赖 socket | `InMemoryPeerTransport` + `FakeStorageEngine` 逐步替换 |

---

## 9. 改造后的目录建议

```text
src/
  replication/
    raft_node.{h,cpp}
    raft_log.{h,cpp}
    snapshot_service.{h,cpp}
    peer_transport.h
    tcp_peer_transport.{h,cpp}
    in_memory_peer_transport.{h,cpp}
    faulty_peer_transport.{h,cpp}
    replica_app.{h,cpp}
    replica_config.h
    replica_builder.{h,cpp}
    object_store.h
    local_object_store.{h,cpp}
    object_store_snapshot_backend.{h,cpp}
  bustub_replica/
    sql_replica_service.{h,cpp}
    sql_command_state_machine.{h,cpp}
    storage_engine.h
    bus_tub_storage_engine.{h,cpp}
    sql_command.{h,cpp}
```

---

## 10. 结论

- **可以按 Ports & Adapters 做**，但必须：
  1. 先拆 `SqlReplicaService` + `StorageEngine`（低风险、测试收益最大）；
  2. 再拆 `PeerTransport`；
  3. 最后拆 `RaftNode`/`SnapshotService`（风险最高，但收益最大）；
  4. 用 `ReplicaConfig/Builder` 收口装配；
  5. 对象存储作为最后一个 Adapter。

- **Raft 算法不动**：
  - 不引入 State 模式；
  - 不重写选举/复制/commit；
  - 只做类边界和依赖注入。

- **验收标准**：
  - 171 用例 + 14 阶段 CI PASS；
  - wire/disk golden 不变；
  - TSan 0；
  - `ReplicaServer` 代码行数下降 ≥50%；
  - SQL 状态机不再直接 include BusTub catalog/table/index。
