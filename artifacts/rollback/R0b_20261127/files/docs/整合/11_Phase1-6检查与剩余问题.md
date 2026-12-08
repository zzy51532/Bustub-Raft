# Phase 1–6 检查与剩余问题

> 时间：2026-11-26。本文是 Phase 1–6 的完成度审计，不是“全部完成”的包装。
> 当前可验证状态：**171 用例（143 复制层 + 28 SQL）、全量 CI PASS、TSan 0、coverage 79.0% 行 / 92.7% 函数、Windows 构建通过**。

---

## 0. 结论

| Phase | 目标 | 状态 |
|---|---|---|
| 1 | `SqlReplicaService` Facade | ✅ 完成（依赖 `SqlStateMachinePort`） |
| 2 | `StorageEngine` Adapter | ✅ 完成（含 SQP3/SQP4 legacy 恢复） |
| 3 | `RaftTransport`/`ClientTransport` Port | ✅ 完成 |
| 4 | `StateMachineHost` | ✅ |
| 4 | `SnapshotService` | ✅ take/send/load/install 已抽出 |
| 4 | `RaftNode` | ❌ 未抽出 |
| 5 | `ReplicaConfig/Builder/ReplicaApp` | ❌ 未开始 |
| 6 | 对象存储 Port | ❌ 未开始 |

**不能声称 Phase 4–6 完成。**

---

## 1. Phase 1：SqlReplicaService

### 已完成

- `src/include/bustub_replica/sql_replica_service.h`
- `src/bustub_replica/sql_replica_service.cpp`
- `src/bustub_replica/CMakeLists.txt`
- `tools/bustub-replica/main.cpp`
- `test/replica/sql_replica_service_test.cpp`

### 检查结果

| 检查项 | 结果 |
|---|---|
| SQL handler 是否从 main 移出 | ✅ |
| session/txn/read policy 行为是否保持 | ✅ |
| SQL metrics 是否随 service 迁移 | ✅ |
| 单测 | 2 个通过 |
| 全量 CI | ✅ |

### 潜在问题

1. `ServerSqlConsensus` 适配器仍在 `main.cpp`，没有单独 `ReplicaApp`；
2. `SqlReplicaService` 仍依赖 `SqlCommandStateMachine` 具体类，不是接口；
3. SQL RPC 仍无版本协商。

---

## 2. Phase 2：StorageEngine

### 已完成

- `storage_engine.h`
- `bus_tub_storage_engine.h/.cpp`
- `sql_state_machine.h` / `sql_state_machine.cpp`
- `CMakeLists.txt`

### 检查结果

| 检查项 | 结果 |
|---|---|
| 执行 SQL 路径是否走 Adapter | ✅ |
| 显式事务 map 是否移入 Adapter | ✅ |
| 物理/文件快照是否移入 Adapter | ✅ |
| state machine 是否不再 include catalog/table_heap/index | ✅ |
| 快照测试 | `SnapshotRestore*`/`FileSnapshotStreamsDatabase` 通过 |
| 全量 CI | ✅ |

### 潜在问题

1. **旧物理快照兼容性已修复**：
   - 新格式 `SQP5` + `DAT1`；
   - 旧 `SQP3`（内存）与 `SQP4`（文件）通过 `RestoreLegacyDatabase` 恢复；
   - `SQLS v2` 逻辑 dump fallback 保留；
   - 新增 `LegacySqp3SnapshotRestores` 测试。
2. `BusTubStorageEngine` 仍直接持有 `BusTubInstance`，但这是 Adapter 的合理边界；
3. `SnapshotFormatVersion()` 已到 5，文档/旧快照需要迁移说明。

---

## 3. Phase 3：Transport Port

### 已完成

- `raft_transport.h`
- `client_transport.h`
- `rpc_metrics.h`
- `tcp_client_transport.h`
- `in_memory_raft_transport.h`
- `faulty_raft_transport.h`
- `tcp_transport.h/cpp`
- `replicated_wal.h/cpp`
- `tools/bustub-replica/main.cpp`
- `tools/bustub-sql-client/main.cpp`
- `tools/raftctl/raftctl.cpp`
- `test/replica/transport_port_test.cpp`

### 检查结果

| 检查项 | 结果 |
|---|---|
| Raft 核心只依赖 RaftTransport | ✅ |
| TcpTransport 实现 Port | ✅ |
| RpcMetricsPort 去掉 dynamic_cast | ✅ |
| InMemory/Faulty Proxy | ✅ |
| ReplicatedWal 依赖 Port | ✅ |
| sql-client/raftctl 依赖 ClientTransport | ✅ |
| 单测 | transport_port_test 4 个通过 |
| 全量 CI | ✅ |

### 潜在问题

1. `TcpTransport` 仍保留内部 `faults_/drop` 字段；`FaultyRaftTransport` 与它存在双份故障注入逻辑（兼容旧测试）；
2. `ReplicatedWal` 仍保留 `SetTcpTransport` 兼容方法；
3. `replication-demo`、`replicationd` 等工具仍有直接 `TcpTransport` 用法，未全部迁移；
4. `ClientTransport` 接口包含 `QueryStats`，仍是较宽的客户端接口。

---

## 4. Phase 4：StateMachineHost / SnapshotService / RaftNode

### 4.1 已完成：StateMachineHost

- `state_machine_host.h`
- `state_machine_host.cpp`
- `CMakeLists.txt`
- `tcp_transport.h/cpp`

| 检查项 | 结果 |
|---|---|
| 状态机锁集中 | ✅ |
| `ApplyCommitted` 使用 `ApplyBatch` | ✅ |
| Query/Snapshot/Restore 走 Host | ✅ |
| 删除 `state_machine_latch_` | ✅ |
| 单测/全量 CI | ✅ |

### 4.2 未完成：SnapshotService

仍留在 `ReplicaServer`：

- `TakeSnapshot`
- `SendSnapshotToPeer`
- `LoadSnapshotForSend`
- snapshot 发送进度
- stage 文件
- chunk budget
- snapshot 指标

影响：

- `ReplicaServer` 仍有 ~3.4k 行；
- 快照逻辑不能独立单测；
- `ReplicaServer` 仍然同时管理 Raft + 快照。

### 4.3 未完成：RaftNode

仍留在 `ReplicaServer`：

- 角色/term/vote；
- RaftLoop；
- StartElection；
- ReplicateOnce；
- AdvanceCommitLocked；
- Propose/Query/Vote/ApplyCommitted；
- next/match/last_ack。

影响：

- God Object 仍然存在；
- Raft 算法无法独立于网络/快照/SQL 做单测；
- 初始化/生命周期仍是 setter 注入。

### 4.4 结论

Phase 4 完成 `StateMachineHost` 与 `SnapshotService`（take/send/load/install）；`RaftNode` 未完成，**不能标为完成**。

---

## 5. Phase 5：ReplicaConfig / Builder / ReplicaApp

### 状态：未开始

当前仍：

- `ReplicaServer(int id, int port)`；
- 20+ setter；
- `main.cpp` 手工组装 `TcpTransport`、`FaultyRaftTransport`、`SqlReplicaService`、`SqlCommandStateMachine`、`SnapshotStore`、`WalLog`、`HardState`。

缺口：

- 无 `ReplicaConfig`；
- 无 `ReplicaBuilder`；
- 无 `ReplicaApp`；
- 无“构造后漏 setter”检测；
- 无嵌入式/测试/生产三种 assembly 的统一入口。

---

## 6. Phase 6：对象存储 Port

### 状态：未开始

当前：

- `SnapshotStore` 只支持本地目录；
- `WalLog` 只支持本地 archive dir；
- `sync_archive_object_store.sh` 只是外部 rclone/aws CLI；
- 没有 `ObjectStore` 接口；
- 没有 S3/OSS SDK 或凭据。

缺口：

- `ObjectStore` Port；
- `LocalObjectStore`；
- `ObjectStoreSnapshotBackend`；
- PITR 从对象存储拉取快照/WAL；
- 端到端恢复验证。

---

## 7. 跨 Phase 问题

### 7.1 必须修的兼容性

1. **旧 SQP3/SQP4 物理快照**：已接入 `RestoreLegacyDatabase`；SQP3 有单测，SQP4 文件级端到端仍缺。
2. **SQL RPC 无版本协商**：
   - 新旧 client/server 混跑可能解码失败；
   - Raft peer 不受影响。
3. **SqlCommand v2 兼容已做**，但 v3 命令旧节点不识别，回滚不兼容。

### 7.2 架构问题

1. `ReplicaServer` 仍是 God Object（~3.4k 行）；
2. `SqlReplicaService` 已依赖 `SqlStateMachinePort`，不再是具体类；
3. `SnapshotService` 缺失，快照逻辑仍与 Raft 生命周期混在一起；
4. `ReplicaConfig/Builder` 缺失，启动装配仍是 setter；
5. `ObjectStore` 缺失，对象存储仍是脚本级。

### 7.3 测试缺口

- 无 `StateMachineHost` 专项并发测试；
- 无 `FaultyRaftTransport` 与真实 Raft 的集成测试（只有单测）；
- 旧 SQP3 有单测；旧 SQP4 文件级端到端仍缺；
- 无真实集群 PITR 端到端演练；
- 无对象存储上传/下载恢复测试；
- 大 DB/大事务压测不足；\n- `multi_node_test.LeaderNoopCommitsBeforeRead` 在 quick CI 偶发一次 no-op 超时，重跑/全量通过；需单独查时序。

---

## 8. 当前可复现验证

| 项 | 结果 |
|---|---|
| SQL 用例 | 28 |
| 复制层用例 | 143 |
| 合计 | 171 |
| 全量 CI | 14 阶段 PASS |
| TSan | 0 races |
| coverage | 79.0% 行（3982/5039）/ 92.7% 函数（332/358） |
| Windows | `bustub-replica.exe` / `bustub-sql-client.exe` / `raftctl.exe` 构建通过 |
| 在线备份 | `verify_backup.sh` PASS |

---

## 9. 下一步建议（按顺序）

1. **Phase 4 收尾**：
   - 先抽 `SnapshotService`（take/send/install + stage + metrics）；
   - 再抽 `RaftNode`（只移动算法，不改 if/switch）；
   - `ReplicaServer` 保留兼容 Facade。
2. **Phase 5**：
   - `ReplicaConfig` + `ReplicaBuilder` + `ReplicaApp`；
   - main 只做参数解析。
3. **Phase 6**：
   - `ObjectStore` 接口 + `LocalObjectStore`；
   - S3 Adapter 只在有 SDK/凭据时启用；
   - PITR 端到端。
4. **兼容性**：
   - 接回 SQP3/SQP4 解析到 `RestoreLegacyDatabase`；
   - SQL RPC 版本协商。

## 10. 诚实状态

> Phase 1–3 完成；Phase 4 只完成 `StateMachineHost`；Phase 5–6 未开始。  
> 当前系统可运行、171 用例/全量 CI 通过，但不能称为“Ports & Adapters 全量重构完成”。
