# 12 RaftNode 拆分方案（只做分析与方案，不改代码）

> 时间：2026-11-26。基线：当前工作区代码，`src/replication/tcp_transport.cpp` 共 **3423 行**。
> 本文只给目标接口、六步拆分、Facade 兼容方案与风险清单，**不包含也不要求任何源代码改动**。
> 相关文档：[10_PortsAdapters具体改造方案.md](10_PortsAdapters具体改造方案.md)（Phase 4 的原始提案）、
> [11_Phase1-6检查与剩余问题.md](11_Phase1-6检查与剩余问题.md)（完成度审计）、
> [07_Step1-4具体实施方案.md](07_Step1-4具体实施方案.md)（协议层 Step 1–4，与本文的 Step 编号无关）。

---

## 0.0 Phase 4 最终状态回填（2026-11-27 20:40）

> 本文写于 Phase 4 执行前（2026-11-26），正文的"现状 / 未完成 / NO-GO"均为**当时快照**，不再是当前状态。
> Phase 4 的 RaftNode 拆分已于 2026-11-27 18:32 完成，19:51 全量 CI PASS；本节按最终状态回填，
> 与正文冲突时以本节与 [`20_Phase4完成报告.md`](20_Phase4完成报告.md) 为准。

| 项 | 最终状态 |
|---|---|
| S4a / S4b（`RaftCore` 聚合、所有权迁入 `RaftNode`） | ✅ 完成（R4b_after 16:21；证据 `artifacts/ci/t08_s4b`） |
| S5a（观测 / 配置 / lease） | ✅ 完成（16:45；`artifacts/ci/t10_s5a`） |
| S5b（持久化 / commit / apply / 日志 GC / v1 安装 / 恢复） | ✅ 完成（17:06；`artifacts/ci/t11_s5b`） |
| S5c（follower 入站 Vote / AppendEntries） | ✅ 完成（17:20；`artifacts/ci/t12_s5c`） |
| S5d（leader 循环 / 客户端路径 / Raft 线程启停） | ✅ 完成（17:44；`artifacts/ci/t13_s5d`） |
| S5e（删除 Facade 的 `raft_core_` 别名，19 个访问器 / 命令） | ✅ 完成（18:16；`artifacts/ci/t14_s5e`） |
| S6（`RaftCore` 解散 + friend / 私有转发删除 + 61 API 定版） | ✅ 完成（R6_after 18:32；`artifacts/ci/t16_s6`） |
| 最终文件行数 | `raft_node.h` **599** / `raft_node.cpp` **1557** / `tcp_transport.h` **660** / `tcp_transport.cpp` **2463**（合计 **5279**） |
| ReplicaServer 兼容公有 API | **61 个**（65 条声明含 ctor/dtor/拷贝禁止项；公有段去注释在 S6 前后逐字不变） |
| 单锁 / 单状态 | `RaftNode` 独占 **40 个** Raft 状态 / 锁 / 指标字段；全仓唯一 Raft 状态锁 `latch_`（沿用原 mutex 对象）；`RaftState` 单一真相；`ReplicaServer` 的 Raft 状态字段 = **0** |
| 测试 / coverage | 全量 CI **14/14 PASS**；**38 个 CI target / 213 用例**（base/ASan/TSan/UBSan 四构建 = 852 次执行，0 失败）；TSan **0 races**、ASan/UBSan/Valgrind **0**；coverage **79.9% 行（4264/5335）/ 92.0% 函数（389/423）** |

> **对本文的直接影响**：§0 的"现状事实"（`tcp_transport.cpp` 3423 行 / `ReplicaServer` 实现 1114–2856 /
> 61 个公有方法 / 70 处 `latch_`）与 §1.2 的目标草图都是 2026-11-26 基线；最终实现以 `raft_node.h` 文件头
> 与 doc20 为准。六步方案全部执行，执行偏差已于 doc20 §1.2 登记（S5e/S6 拆分、`RaftDeps` 15 个借用钩子、
> `client_messages.h` 新文件）。

## 0. 结论（先看这 6 条）

1. **可以拆，但"字段 + 唯一 Raft 锁"是一个不可分割的原子边界**；本文用"过渡聚合 `RaftCore` + 引用别名"把这条边界切成两个**机械替换、行为零变化、每步可编译可测**的 commit，避免一次性搬 1000+ 行。
2. 六个步骤里真正有风险的只有 **S4（状态/锁迁入）** 和 **S5（算法方法迁移）**；S1/S2/S3 是低风险准备，S6 是收口验证。
3. **ReplicaServer 必须保留全部 61 个公有方法的兼容 Facade**；21 个测试文件 + 2 个工具直接构造它，不应改一行（§3）。
4. 拆分前必须先还三笔"现状债"，否则会把缺陷一起搬进新类：**`RaftState` 只写不读（影子状态）**、**13 个快照死字段**、**`raft_snapshot_send_ratio` 恒为 0**（§0.2）。
5. 目标形态是 `RaftNode`（Raft 算法 + Raft 状态 + 唯一 Raft 锁）+ `SnapshotService`（已有，需收尾）+ `ReplicaServer`（网络/Wire/装配/SQL/SQL 快照编排的 Facade）；存储、状态机、快照文件**仍由 Facade 拥有**，RaftNode 只借指针。
6. **不建议一次改完**：12 条具体风险见 §4，其中"不可编译窗口""锁序不复检""时序等价无法用失败定位"是无法用加班抵消的。

### 0.1 现状事实（本文所有判断的证据）

| 事实 | 数值 / 证据位置 |
|---|---|
| `tcp_transport.cpp` 总行数 | 3423 行 |
| `ReplicaServer` 实现区间 | 1114–2856（约 1743 行；其中待搬 Raft 算法约 1070 行） |
| `ReplicaServer` 类声明（头文件） | `tcp_transport.h:261-571` |
| 公有方法数 | **61 个**（`tcp_transport.h:262-424`） |
| 唯一 Raft 锁 `latch_` 的使用点 | **70 处**（全文件） |
| 4 个散装状态字段的引用 | `role_` 41 + `current_term_` 61 + `voted_for_` 16 + `leader_id_` 19 ≈ **137 处** |
| `RaftState`（`raft_state.h`）的接线程度 | `tcp_transport.cpp` 中 **14 次写 `raft_state_.SetRole(...)`、0 次读**；`raft_state_` 字段在 `tcp_transport.h:526` |
| 已抽出但残留的快照影子字段 | **13 个**（`tcp_transport.h:467-468, 472-491` 中除指标对象外的全部） |
| 直接使用 `ReplicaServer` 的测试文件 | **21 个**（全部在 `test/recovery/`） |
| 直接使用 `ReplicaServer` 的工具 | 2 个：`tools/bustub-replica/main.cpp`、`tools/replicationd/replicationd.cpp` |
| `ReplicaServer` 构造点（文本级） | 12 处；其中 `ReplicaServer probe{0, port}`（只 `Start()`、不配置）是常见用法 |
| CI 复制层目标 | `scripts/linux/ci.sh` 的 `TARGETS` 共 **33** 个；`test/replica`+`test/recovery` 共 **37** 个测试二进制，**4 个不在 CI TARGETS**：`raft_state_test`、`transport_port_test`、`sql_replica_service_test`、`log_recovery_test` |
| 消息结构体位置 | `tcp_transport.h:49-204`（`AppendEntriesRequest`…`ReplicaStats`）；导致 `in_memory_raft_transport.h`、`faulty_raft_transport.h`、`client_transport.h`、`snapshot_service.cpp` 反向 include `tcp_transport.h` |
| 文档与代码不同步 | `11_Phase1-6检查与剩余问题.md` §4.2 称 `SnapshotService` 未抽出，但当前代码已有 `snapshot_service.h/cpp` 且 `ReplicaServer` 已转发 take/send/load/install-chunk（`tcp_transport.cpp:1497-1541`）。**本方案以代码为准**。 |

### 0.2 三笔必须先还的债

| 债 | 证据 | 为什么必须先在拆分前处理 |
|---|---|---|
| **影子状态**：`raft_state_` 只写不读，"真状态"仍是 `role_/current_term_/voted_for_/leader_id_` 四个字段 | `raft_state_.SetRole` 14 处（1149、1173、1873、1952、1965、1983、1991、2021、2036、2050、2076、2145、2341、2556）；`raft_state_` 的 `CurrentTerm()/VotedFor()/LeaderId()` 在全仓库 0 次读取 | 若直接拆类，会把"双写影子"一起搬走，以后无法判断 term/vote 的真相；建议 S1 先把四个字段删掉、让编译器逐处驱动替换 |
| **13 个快照死字段**：`SnapshotService` 已接管，`ReplicaServer` 还留着一份从不更新的副本 | `snapshot_index_`/`snapshot_bytes_`/`snapshot_chunk_budget_`/`snapshot_stage_*`/`snapshot_take_latch_` 在 cpp 中 **0 次**使用；`snapshot_offset_`/`snapshot_send_index_`/`snapshot_send_total_bytes_`/`last_snapshot_attempt_`/`snapshot_send_latch_` 只在指标 lambda（1685-1695）与 `SetClusterPorts`（1730-1733）出现 | 直接迁移会把"永不更新的状态"带进新类，扩大测试盲区；S3 先删，缩小 S4 迁移面 |
| **`raft_snapshot_send_ratio` 恒为 0** | 指标读 `ReplicaServer` 的死副本（1685-1695），而进度只写在 `SnapshotService`（`snapshot_service.cpp:150-224`）；全仓库无测试/脚本引用该指标名 | 若 S4 后 RaftNode 不再拥有该字段，会顺手"修错"或"删错"；S3 明确修掉：`SnapshotService` 暴露 `SendProgress(peer)` |

### 0.3 复现本文证据的命令（只读，不改代码）

```powershell
# Windows PowerShell（仓库根目录）
(Get-Content .\src\replication\tcp_transport.cpp).Count                      # 3423
(Select-String -Path .\src\replication\tcp_transport.cpp -Pattern '\blatch_\b' -AllMatches).Matches.Count
(Select-String -Path .\src\replication\tcp_transport.cpp -Pattern 'raft_state_\.' -AllMatches).Matches.Count
# 0 次读取 RaftState 的 getter（无输出即证明）
Select-String -Path .\src\replication\*.cpp -Pattern 'raft_state_\.(CurrentTerm|VotedFor|LeaderId|RoleValue|SnapshotHardState)'
$files = Get-ChildItem .\test -Recurse -Filter *.cpp
($files | Select-String -Pattern 'ReplicaServer' -List).Count                  # 21
```

```bash
# Linux/WSL（同义）
rg -c '\blatch_\b' src/replication/tcp_transport.cpp
rg -c 'raft_state_\.' src/replication/tcp_transport.cpp
rg -l 'ReplicaServer' test tools | wc -l
sed -n '30p' scripts/linux/ci.sh   # 查看 CI TARGETS
```

---

## 1. RaftNode 目标接口 / 字段

### 1.1 职责边界

**RaftNode 负责（做）**

- 角色 / `currentTerm` / `votedFor` / `leaderId` 的单一真相；
- 日志状态：`LogStore`、`commitIndex`、`lastApplied`、`persistedIndex`、`currentTermCommitted`；
- 选举 / PreVote / CheckQuorum / 心跳 / 复制 / `nextIndex` / `matchIndex` / `lastAck`；
- EPoll 无关的算法：`Apply(AppendEntries)`、`Vote`、`Propose`、`Query`（ReadIndex + lease）；
- 持久化调用：WAL 组提交、hard state fsync（顺序保持"先 fsync 再回 ACK"）；
- 提交推进后的状态机 Apply（`StateMachineHost::ApplyBatch`，锁外调用）；
- 唯一 Raft 锁 `latch_` 与 follower 串行锁 `apply_latch_`；
- Raft 线程（原 `RaftLoop`）的启动/停止。

**RaftNode 不负责（不做）**

- socket / accept / 每条连接一个 worker（留在 `ReplicaServer`）；
- Wire 编解码（`Encode*/Decode*`，留在 `tcp_transport.cpp`）；
- WAL/Snapshot 文件的创建、恢复编排（`RecoverFromWal`、`SetWalStorage` 留在 Facade）；
- 状态机与快照存储的所有权（`StateMachineHost`、`SnapshotStore`、`SnapshotService` 由 Facade 拥有）；
- SQL 命令格式与执行（`SetSqlHandler`、`HandleSql` 留在 Facade / `SqlReplicaService`）；
- 指标注册、Prometheus 文本、日志事件配置。

### 1.2 目标头文件（草图，S6 之后的形态）

```cpp
// src/include/replication/raft_node.h  —— 目标形态
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "replication/log_store.h"
#include "replication/metrics.h"
#include "replication/raft_state.h"
#include "replication/raft_types.h"
#include "replication/wal_entry.h"

namespace bustub::replication {

// 依赖与消息只用前向声明：RaftNode 头文件绝不 include tcp_transport.h（否则循环依赖）
class RaftTransport;
class WalWriter;
class HardState;
class SnapshotFile;
class StateMachineHost;
class SnapshotService;

struct AppendEntriesRequest;  struct AppendEntriesReply;
struct RequestVoteRequest;    struct RequestVoteReply;
struct SnapshotRequest;       struct SnapshotReply;
struct SnapshotChunkRequest;  struct SnapshotChunkReply;
struct ProposeRequest;        struct ProposeReply;
struct QueryRequest;          struct QueryReply;

struct RaftConfig {
  int node_id{0};
  std::vector<int> peer_ports;          // 下标 = 节点 id（含自身那一项）
  int heartbeat_ms{50};
  int election_timeout_ms{300};
  bool lease_read_enabled{false};
  int lease_duration_ms{150};
  int max_clock_drift_ms{20};
};

/** 全部是借来的指针（非拥有）：依赖对象的生命周期必须长于 RaftNode。 */
struct RaftDeps {
  RaftTransport *transport{nullptr};
  WalWriter *wal_writer{nullptr};
  HardState *hard_state{nullptr};
  SnapshotFile *snapshot_file{nullptr};         // v1 全量快照（历史路径）
  StateMachineHost *state_machine_host{nullptr};
  SnapshotService *snapshot_service{nullptr};
};

/** 仿 snapshot_service.h 的 SnapshotMetrics：指标对象由 Facade 拥有，RaftNode 只借指针。 */
struct RaftMetrics {
  std::atomic<int> *persist_errors{nullptr};
  Counter *appends_total{nullptr};
  Counter *append_rejects_total{nullptr};
  Counter *elections_total{nullptr};
  Counter *leader_changes_total{nullptr};
  Counter *propose_failures_total{nullptr};
  Counter *wal_compactions_total{nullptr};
  Counter *lease_renewals_total{nullptr};
  Counter *lease_reads_total{nullptr};
  Counter *readindex_fallbacks_total{nullptr};
  Histogram *propose_latency{nullptr};
  Histogram *wal_append_latency{nullptr};
};

/** 一次加锁取齐多字段：供 Stats()/HandleSql()/日志使用，避免"term 新、role 旧"的撕裂读。 */
struct RaftView {
  Role role{Role::FOLLOWER};
  int current_term{0};
  int leader_id{-1};
  int commit_index{0};
  int last_log_index{0};
  int last_applied{0};
  bool current_term_committed{false};
  bool lease_valid{false};
};

class RaftNode {
 public:
  explicit RaftNode(RaftConfig config, RaftDeps deps = {}, RaftMetrics metrics = {});
  ~RaftNode();                                   // 内部 Stop()，幂等
  RaftNode(const RaftNode &) = delete;
  auto operator=(const RaftNode &) -> RaftNode & = delete;

  // ---- 装配（构造后、Start 之前；与现有 setter 一一对应）----
  void SetWalWriter(WalWriter *wal);
  void SetTransport(RaftTransport *transport);
  void SetHardState(HardState *hard_state);
  void SetSnapshotFile(SnapshotFile *snapshot_file);
  void SetStateMachineHost(StateMachineHost *host);
  void SetSnapshotService(SnapshotService *snapshots);
  void SetMetrics(RaftMetrics metrics);
  void SetClusterPorts(std::vector<int> ports);
  void SetHeartbeatMs(int ms);
  void SetElectionTimeoutMs(int ms);
  void SetLeaseReadEnabled(bool enabled);
  void SetLeaseDurationMs(int ms);
  void SetMaxClockDriftMs(int ms);

  // ---- 生命周期 ----
  auto Start() -> bool;      // 等价当前 StartRaft()：起 RaftLoop；幂等
  void Stop();               // 等价当前 StopRaft()：停并 join；幂等
  auto Running() const -> bool;

  // ---- 客户端路径 ----
  auto Propose(const std::string &payload, lsn_t lsn) -> ProposeReply;
  auto Query(const QueryRequest &request) -> QueryReply;

  // ---- 入站 RPC（由 Facade 的 ServeConnection 调）----
  // 注意：分块安装 InstallSnapshotChunk 由 Facade 直接转 SnapshotService，不进 RaftNode。
  auto Vote(const RequestVoteRequest &request) -> RequestVoteReply;
  auto AppendEntries(const AppendEntriesRequest &request) -> AppendEntriesReply;   // 原 Apply
  auto InstallSnapshot(const SnapshotRequest &request) -> SnapshotReply;           // v1 全量安装

  // ---- 启动期恢复（必须在 Start() 之前）----
  auto LoadHardState(std::string *error) -> bool;
  void RestoreLog(int base_index, int base_term, const std::vector<WalEntry> &tail);
  auto CompactWal(int upto_index) -> bool;       // 日志 GC：<= upto 已进快照

  // ---- 观测 ----
  auto View() -> RaftView;
  auto Term() -> int;
  auto CommitIndex() -> int;
  auto LogSize() -> int;
  auto InMemoryLogSize() -> std::size_t;
  auto LastApplied() -> int;
  auto CurrentTermCommitted() -> bool;
  auto GetRole() -> Role;
  auto LeaderId() -> int;
  auto NodeId() const -> int;
  auto PeerCount() -> int;
  auto BaseIndex() -> int;
  auto TermAt(int index) -> int;                 // 保留 "index==base → 0" 的现有语义
  auto PeerMatchIndex(int peer) -> int;
  auto PeerNextIndex(int peer) -> int;
  auto PeerLastAckSeconds(int peer) -> double;
  auto LeaseValid() -> bool;
  auto WalFsyncCount() -> std::uint64_t;

  // ---- 给 SnapshotService 的写入口（SnapshotContext 回调）----
  void CompactLogTo(int index);
  void ResetLogToBase(int index, int term);
  void OnSnapshotSent(int peer, int index);
  void OnHigherTerm(int term);
  auto AdoptLeader(int term, int leader_id) -> bool;

 private:
  // ===== 唯一 Raft 锁：保护下面所有可变状态 =====
  mutable std::mutex latch_;
  RaftState state_;                              // role/term/vote/leader 单一真相
  LogStore log_;
  int commit_index_{0};
  int persisted_index_{0};
  int last_applied_{0};
  bool current_term_committed_{false};
  std::mutex apply_latch_;                       // follower 侧整条 AppendEntries 串行化
  std::vector<int> next_index_;
  std::vector<int> match_index_;
  std::vector<std::chrono::steady_clock::time_point> last_ack_;
  std::chrono::steady_clock::time_point election_deadline_{};
  std::chrono::steady_clock::time_point leader_since_{};
  std::chrono::steady_clock::time_point last_round_{};
  std::chrono::steady_clock::time_point lease_expiry_{};
  int lease_term_{-1};
  std::atomic<int> wal_base_index_{0};
  std::thread thread_;
  std::atomic<bool> stop_{false};
  bool running_{false};

  RaftConfig config_;
  RaftDeps deps_;
  RaftMetrics metrics_;

  // ===== 内部实现（原 ReplicaServer 私有方法，逐行搬入）=====
  void RaftLoop();
  auto StartElection() -> bool;
  void ReplicateOnce();
  void AdvanceCommitLocked();
  auto MajorityIndexLocked() const -> int;
  void ResetElectionDeadlineLocked();
  auto PersistHardStateLocked() -> bool;
  void ApplyCommitted();
  void InvalidateLeaseLocked() { lease_term_ = -1; }
  auto SendSnapshotToPeer(int peer) -> bool;
};

}  // namespace bustub::replication
```

> 关键点：`raft_node.h` 只 include 轻量头（`log_store.h`/`metrics.h`/`raft_state.h`/`raft_types.h`/`wal_entry.h`），
> 不 include `tcp_transport.h`/`snapshot_service.h`/`state_machine_host.h`/`wal_writer.h`；
> 消息结构体靠**前向声明 + cpp 内 include**，这是打破循环依赖的硬约束（见 §4-R4）。

### 1.3 目标字段表（谁受哪把锁保护）

| 字段 | 目标类型 | 保护 | 说明 |
|---|---|---|---|
| `latch_` | `std::mutex` | — | **唯一 Raft 锁**；原 `ReplicaServer::latch_` 原样搬过去，不新增第二把 |
| `state_` | `RaftState` | `latch_` | 替代 `role_/current_term_/voted_for_/leader_id_` 四个字段（S1 完成） |
| `log_` | `LogStore` | `latch_` | 逻辑下标 1 起，支持前缀压缩 |
| `commit_index_` / `last_applied_` / `persisted_index_` / `current_term_committed_` | `int`/`bool` | `latch_` | 原样 |
| `apply_latch_` | `std::mutex` | — | follower 的整条 AppendEntries 串行化；**先于 `latch_` 获取** |
| `next_index_` / `match_index_` / `last_ack_` | `vector`，按节点 id | `latch_` | 原样 |
| `election_deadline_` / `leader_since_` / `last_round_` | `time_point` | `latch_` | 原样 |
| `lease_expiry_` / `lease_term_` | `time_point`/`int` | `latch_` | 原样；`InvalidateLeaseLocked` 保留 |
| `wal_base_index_` | `std::atomic<int>` | 原子 | 原 `ReplicaServer::wal_base_index_` |
| `peer_ports_` / `node_id_` / `heartbeat_ms_` / `election_timeout_ms_` / lease 配置 | 配置 | `latch_` | 只在 Start 前写；测试通过 `Set*` 在 `Start()` 前后都可能调用，需保留锁内执行 |
| `thread_` / `stop_` / `running_` | 线程 | `stop_` 原子 + join | 原 `raft_thread_/raft_stop_` |
| `deps_` / `metrics_` | 借来的指针 | Start 前写 | 由 Facade 在装配期注入 |
| `std::atomic<int> *persist_errors` | 借指针 | 原子 | 与 `SnapshotService` 共享同一个计数器 |

> 明确**不搬**：`id_/port_/bind_address_/auth_token_/fault_injection_enabled_`（网络身份）、
> `listen_socket_/connections_/workers_/requests_/rejected_/max_connections_/started_at_`（服务端）、
> `sql_handler_/snapshot_store_/state_machine_host_/snapshot_service_/snapshot_file_`（Facade 拥有的组件）。

### 1.4 依赖注入与回调表

| 依赖 | 当前来源 | 目标持有方式 | 生命周期约束 |
|---|---|---|---|
| 出站 RPC | `ReplicaServer::transport_`（`tcp_transport.h:521`） | `RaftDeps::transport`（借用） | 测试里 transport 常比 server 长寿；`ReplicatedWal` 要求 transport 晚析构（`replication_concurrency_test.cpp:89`） |
| WAL 组提交 | `ReplicaServer::wal_writer_`（`unique_ptr`，1421-1427 创建） | `RaftDeps::wal_writer`（借用） | 只能 `Start()` 前替换；`Shutdown()` 里 `RaftNode::Stop()` 之后才 `wal_writer_->Stop()` |
| hard state fsync | `ReplicaServer::hard_state_`（349 行 setter） | `RaftDeps::hard_state`（借用） | `nullptr` = 不持久化，`PersistHardStateLocked` 直接返回 true（现有语义，必须保持） |
| 状态机 Apply | `ReplicaServer::state_machine_host_`（`unique_ptr`，1489-1495） | `RaftDeps::state_machine_host`（借用） | `nullptr` = 无状态机，`ApplyCommitted` 直接 return（现有语义） |
| 快照发送 / 进度 | `ReplicaServer::snapshot_service_`（`unique_ptr`，1196-1206） | `RaftDeps::snapshot_service`（借用） | RaftNode 只在**不持 `latch_`** 时调 `SendToPeer` / `Store()` |
| v1 全量快照 | `ReplicaServer::snapshot_file_`（313 行 setter） | `RaftDeps::snapshot_file`（借用） | 仅 legacy `InstallSnapshot` 使用；v2 走 SnapshotService |
| 失败计数 | `ReplicaServer::persist_errors_`（451） | `RaftMetrics::persist_errors`（借用） | 原子；SnapshotService 也通过 `SnapshotMetrics` 加同一个计数器 |
| 指标对象 | `ReplicaServer` 的 Counter/Histogram 成员（552-563） | `RaftMetrics` 借指针 | Facade 注册到 `MetricsRegistry` 时必须地址稳定（RaftNode 常驻，不重建） |

**反向回调（SnapshotService → RaftNode）**：`snapshot_service.h:23-37` 的 `SnapshotContext` 由 **Facade 构造**，lambda 调 RaftNode 的公开方法；`raft_node.h` 不出现 `SnapshotContext` 类型，避免头上加头依赖。

| `SnapshotContext` 字段 | 目标 RaftNode 方法 |
|---|---|
| `last_applied` | `LastApplied()` |
| `term_at` | `TermAt(index)`（保留 `index == BaseIndex()` 返回 0 的特殊语义） |
| `base_index` | `BaseIndex()` |
| `compact_raft_log` | `CompactLogTo(index)` |
| `compact_wal` | `CompactWal(index)`（沿用 Facade 的 WAL 回收实现） |
| `current_term` | `Term()` |
| `node_id` | `NodeId()` |
| `peer_count` | `PeerCount()` |
| `on_higher_term` | `OnHigherTerm(term)` |
| `on_snapshot_sent` | `OnSnapshotSent(peer, index)` |
| `adopt_leader` | `AdoptLeader(term, leader_id)` |
| `last_log_index` | `LogSize()` |
| `install_base` | `ResetLogToBase(index, term)` |

### 1.5 线程模型（拆分后不变，只是入口换类）

| 线程 | 入口 | 与 RaftNode 的交互 |
|---|---|---|
| Raft 线程（1 条） | `RaftNode::Start()` → `RaftLoop()` | 锁内算选举/复制/commit；锁外发 RPC、写 WAL、Apply 状态机 |
| 连接 worker（每连接 1 条） | `ReplicaServer::ServeConnection`（2689-2856） | `Vote`/`AppendEntries`/`Propose`/`Query`/`InstallSnapshot*` 各自进 RaftNode 加锁 |
| 调用方线程（测试/工具） | 直接调用 Facade 公有方法 | 与 worker 同一路径；`Propose` 内部还会驱动 `ReplicateOnce` |
| SnapshotService 调用线程 | `TakeSnapshot` / `SendToPeer` | 经 `SnapshotContext` 回调进 RaftNode（各自加锁） |
| 停机线程 | `ReplicaServer::Shutdown`（1790-1796） | `RaftNode::Stop()` → `ReplicaServer::Stop()` → `WalWriter::Stop()` |

### 1.6 锁序不变量（建议直接写进 `raft_node.h` 文件头注释）

1. `apply_latch_` → `latch_`：follower 的 `AppendEntries` 先拿 `apply_latch_`，再在内部短临界区拿 `latch_`。
2. 快照侧的锁（`take_latch_/stage_latch_/send_latch_`）→ `latch_`：仅通过 `SnapshotContext` 回调发生。
3. 持有 `latch_` 时**禁止**：任何 RPC、WAL 写入/fsync（`PersistHardStateLocked` 是唯一历史例外，见 §4-R7）、`StateMachineHost` 调用、SnapshotService 调用、文件 IO。
4. `StateMachineHost::latch_` 与 `latch_` **不嵌套**：`ApplyCommitted` 的"锁内取区间 → 锁外 Apply → 锁内推进"结构必须原样保留。
5. **禁止** `latch_` → 快照锁 的反向顺序；RaftNode 在持 `latch_` 时不得调 `SnapshotService`。
6. Facade 不得持自己的锁再调 RaftNode。
7. 指标 gauge 回调只做只读访问（内部加锁、可重入），不得进入写路径。

---

## 2. 六个小步骤

### 2.0 统一约定（每一步都遵守）

- **纯移动原则**：只允许"改类名/加 `raft_node_->`/删字段/加转发"，禁止改 `if/else/switch` 顺序、常量、超时、sleep、日志文案。
- 每一步至少一个独立 commit（可回滚），commit message 前缀 `refactor(raft):`；S4/S5 因原子边界/共享锁语义拆成多个子 commit，子 commit 也必须各自可编译可测。
- 每步结束必须：Windows 构建通过、Linux 全量复制层测试通过；涉及锁的步骤额外跑 TSan。
- 命令模板（下文每步只列 `<TARGETS>`，套用这三个模板）：

```powershell
# Windows（MinGW，构建目录 build/）
cmake --build build -j 8 --target <TARGETS>
.\build\test\<target>.exe --gtest_brief=1
```

```bash
# Linux/WSL（构建目录 build-linux/）
cmake --build build-linux -j16 --target <TARGETS>
./build-linux/test/<target> --gtest_brief=1
ctest --test-dir build-linux -R '<TestGroupRegex>' --output-on-failure
```

```bash
# 仅 Linux/WSL 可用：TSan（照抄 scripts/linux/ci.sh 的构造方式）
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build build-tsan -j"$(nproc)" --target <TARGETS>
TSAN_OPTIONS="halt_on_error=0" ./build-tsan/test/<target> --gtest_brief=1
```

- 压测模板：`<target> --gtest_repeat=10 --gtest_shuffle --gtest_brief=1`。
- 全量：`cmake --build build-linux -j16 --target build-tests && ctest --test-dir build-linux -j8 --output-on-failure`，
  或 `bash scripts/linux/ci.sh --quick`；完整版 `bash scripts/linux/ci.sh`（ASan/TSan/UBSan/Valgrind/覆盖率）。

---

### 步骤 1：`RaftState` 单一真相化（0.5–1 天）

**目标**：删掉 `role_`/`current_term_`/`voted_for_`/`leader_id_` 四个字段（`tcp_transport.h:441-443`、`524`、`527`），让 `raft_state_` 成为唯一真相；编译器逐处报错驱动替换（≈137 处）。这一步**不移动任何方法、不改锁、不改线程**。

**移动 / 改动清单**

| 对象 | 位置 | 动作 |
|---|---|---|
| `role_` / `current_term_` / `voted_for_` / `leader_id_` | `tcp_transport.h:441-443, 524, 527` | 删除字段 |
| 14 处 `role_ = ...; raft_state_.SetRole(role_);` | `tcp_transport.cpp:1149, 1173, 1873, 1952, 1965, 1983, 1991, 2021, 2036, 2050, 2076, 2145, 2341, 2556` | 合并为一次 `raft_state_.SetRole(...)` |
| `on_higher_term` 回调 | `tcp_transport.cpp:1143-1154` | `SetCurrentTerm/SetVotedFor(-1)/SetRole(FOLLOWER)/SetLeaderId(-1)` 后 `PersistHardStateLocked()` |
| `adopt_leader` 回调 | `tcp_transport.cpp:1163-1178` | **保留现有语义**：只有 `term > current` 才清票；`term == current` 时只改 role/leader（见下方陷阱） |
| `PersistHardStateLocked` | `tcp_transport.cpp:2398-2408` | 用 `raft_state_.SnapshotHardState()` 一次取 `(term, voted_for)`（`raft_state.h:50` 就是为此设计） |
| `LoadHardState` | `tcp_transport.cpp:1408-1419` | `SetCurrentTerm/SetVotedFor` |
| 其余读写 | 全文件 | 机械替换为 getter/setter |

**依赖回调**：无。

**锁 / 线程风险**

- 同一把 `latch_`，线程模型零变化 → 风险集中在"替换语义"而非并发。
- **陷阱 1**：不要用 `RaftState::StepDown(term, leader)` 替换 `adopt_leader`。`StepDown`（`raft_state.h:63-68`）**无条件清票**；而 `adopt_leader` 在 `term == current` 时不清票（1168-1171）。直接替换 = 改变投票安全性。
- **陷阱 2**：`on_higher_term`（1143-1154）在 `term > current` 时把 `leader_id_` 置 -1；`AdoptLeader` 语义相反（记录 leader）。两处不能合并成一个 helper。
- **陷阱 3**：`PersistHardStateLocked` 必须在同一临界区内取到"term + vote"的一致快照，否则可能落盘"新 term 配旧票"——用 `SnapshotHardState()`，不要分两次 getter。
- 验收信号：`grep 'current_term_\|voted_for_\|leader_id_\|\brole_\b' tcp_transport.cpp` 结果只剩 `raft_state_`。

**测试命令**

- Windows：`<TARGETS> = raft_state_test election_test prevote_test multi_node_test durability_test symmetric_raft_test`
- Linux：同上 + `ctest --test-dir build-linux -R 'RaftStateTest|ElectionTest|PreVoteTest|MultiNodeTest|DurabilityTest|SymmetricRaftTest' --output-on-failure`
- 额外：`raft_state_test` 目前**不在** `scripts/linux/ci.sh` 的 TARGETS 里（§0.1），先在本地单跑；S6 一并补进 CI。

**验收 / 回滚**

- 现有 `test/replica/raft_state_test.cpp` 的 8 个用例全过（`StepDown` 语义未被动过）；
- `election/prevote/multi_node/durability` 全过（term/vote 落盘行为不变）；
- 回滚：单 commit revert，无依赖。

---

### 步骤 2：抽 `raft_messages.h` + `RaftNode` 骨架与纯函数（1–1.5 天）

**目标**：解决"头文件循环依赖"这块**硬前置**，并建立可单测的纯算法内核（无状态、无锁、无线程）。

**移动 / 改动清单**

| 对象 | 当前位置 | 目标位置 |
|---|---|---|
| Raft RPC 结构体 8 个：`AppendEntriesRequest/Reply`、`RequestVoteRequest/Reply`、`SnapshotRequest/Reply`、`SnapshotChunkRequest/Reply` | `tcp_transport.h:50-108` | 新文件 `src/include/replication/raft_messages.h` |
| 客户端 RPC 结构体 4 个：`ProposeRequest/Reply`、`QueryRequest/Reply` | `tcp_transport.h:111-136` | 同上（RaftNode 接口要返回 `ProposeReply/QueryReply`） |
| SQL/管理类：`PeerFaults*`、`TakeSnapshotReply`、`SqlReadPolicy/SqlRequest/SqlReply`、`ReplicaStats` | `tcp_transport.h:138-249` | 建议另建 `replica_messages.h`（让 `client_transport.h` 不再 include `tcp_transport.h`）；本步可先留在原处，标 TODO |
| `#include "replication/tcp_transport.h"` | `in_memory_raft_transport.h:11`、`faulty_raft_transport.h`、`snapshot_service.cpp:14`、`client_transport.h:7` | 改 include `raft_messages.h`（消息头消费方） |
| 纯函数 3 个（新） | `MajorityIndexLocked`（1821-1833）、`AdvanceCommitLocked`（1835-1846）、`ResetElectionDeadlineLocked` 的随机区间（1808-1819） | `raft_node.h/.cpp` 的 `RaftNode` 静态方法；原方法保留一行调用 |
| 新文件 | — | `src/include/replication/raft_node.h`、`src/replication/raft_node.cpp`、`test/replica/raft_node_test.cpp` |
| 构建 | `src/replication/CMakeLists.txt:1-21` | 加 `raft_node.cpp` |

**依赖回调**：无（纯函数，输入输出都是参数）。`RandomizedElectionTimeout` 的 thread_local RNG（1811-1815）随函数搬走，仍是 thread_local，调用线程集合不变 → 等价。

**锁 / 线程风险**

- 零锁变化；唯一风险是"纯函数化"时把 `n == 0`、`candidate < commit`、`TermAt(base)` 等边界改错。
- `MajorityIndexLocked` 当前用 `cluster_ports_.size()` 作为 `n`、用 `match_index_[]` 索引（1821-1833）。纯函数改成以 `match_index.size()` 为 `n` 后，调用方必须保证"`SetClusterPorts` 已把 `next/match/last_ack` 扩到同样大小"（现在 `SetClusterPorts` 1730-1733 只扩了死字段 + 1727-1729 扩了活的，需在 S3/S4 时对齐）。
- `AdvanceCommitLocked` 的 `current_term_committed_ = (commit > base && TermAt(commit) == current_term)`（1843-1845）必须逐字保留。

**测试命令**

- Windows：`<TARGETS> = raft_node_test election_test multi_node_test partition_test metrics_test`
- Linux：`ctest --test-dir build-linux -R 'RaftNodeTest|ElectionTest|MultiNodeTest|PartitionTest|MetricsTest' --output-on-failure`
- `raft_node_test.cpp` 建议用例：
  - `MajorityIndex`：n=0 → 返回 self last index；n=1；n=3 `{5,3,1}` → 3；n=5；`match_index` 乱序；
  - `ComputeCommitAdvance`：候选条目在当前任期 → 推进并置 `current_term_committed`；候选是旧任期 → 不推进；`candidate < commit` → 不变；commit 落在 base 上 → `term_committed=false`；
  - `NextElectionDeadline`：落在 `[timeout + id*47, 2*timeout + id*47]`；不同 id 区间不重叠；连续调用不同节点单调随机。

**验收 / 回滚**

- 新单测全过；`election/multi_node/partition` 行为不变；`check_layers.sh` 通过（`raft_node.h` 不 include `replicated_wal.h`）。
- 回滚：本步纯新增 + 一行转发，revert 无风险。

---

### 步骤 3：清理 13 个快照死字段 + SnapshotService 收尾 + 指标修正（0.5–1 天）

**目标**：把"已抽出但没擦干净"的残留清掉，缩小 S4 迁移面；同时修掉恒 0 指标。

**移动 / 改动清单**

| 对象 | 位置 | 动作 |
|---|---|---|
| `snapshot_index_` / `snapshot_bytes_` | `tcp_transport.h:467-468` | 删除（cpp 中 0 引用，已由 `snapshot_service_` 提供） |
| `snapshot_offset_` / `snapshot_send_index_` / `snapshot_send_total_bytes_` / `last_snapshot_attempt_` | `tcp_transport.h:472-478` | 删除（只被 1730-1733 赋值、1685-1695 指标读取） |
| `snapshot_send_latch_` | `tcp_transport.h:479` | 删除（只为上面的死副本加锁） |
| `snapshot_chunk_budget_` | `tcp_transport.h:480` | 删除（`SetSnapshotChunkBudget` 已转发到 `snapshot_service_`，341 行） |
| `snapshot_stage_latch_` / `snapshot_stage_index_` / `snapshot_stage_bytes_` / `snapshot_stage_path_` | `tcp_transport.h:485-491` | 删除（已整体搬进 `SnapshotService`） |
| `snapshot_take_latch_` | `tcp_transport.h:488` | 删除（`SnapshotService::take_latch_` 接管） |
| `SetClusterPorts` 里的 4 行死赋值 | `tcp_transport.cpp:1730-1733` | 删除 |
| `raft_snapshot_send_ratio` gauge | `tcp_transport.cpp:1685-1695` | `SnapshotService` 新增 `auto SendProgress(int peer) -> double`（读 `send_latch_` 保护的 `snapshot_offset_/snapshot_send_total_bytes_`）；gauge 改为调用它 |
| `snapshot_send_latency` 双重观测 | `snapshot_service.cpp:228-231` + `tcp_transport.cpp:2177-2181` | 每次发送被 `Observe` 两次；建议本步只留 SnapshotService 内的那次（这样 S5d 的 `ReplicateOnce` 就不需要再借这个 Histogram）。**会改变指标数值**，commit message 明记；`metrics_test` 只断言指标存在（`metrics_test.cpp:204`），不会失败 |

**依赖回调**：Facade → SnapshotService 多一个只读访问器。

**锁 / 线程风险**

- 删除字段本身零风险；`SendProgress` 只取 `send_latch_`，**不得**在持 `latch_` 时调用（gauge 回调线程不持 `latch_`，OK）。
- `SnapshotService::SendToPeer` 内部短持 `send_latch_` 后释放再调 `context_.current_term()`（`snapshot_service.cpp:150-170`）——保持这个"锁外回调"结构，否则新增的 `SendProgress` 会与 `on_higher_term` 形成快照锁 → Raft 锁的交叉。

**测试命令**

- Windows：`<TARGETS> = metrics_test chunked_snapshot_test snapshot_state_test compaction_test snapshot_test`
- Linux：`ctest --test-dir build-linux -R 'MetricsTest|ChunkedSnapshot|SnapshotState|CompactionTest|SnapshotTest' --output-on-failure`
- 指标验证：启动单节点后 `curl -s http://127.0.0.1:<metrics_port>/metrics | Select-String raft_snapshot`（Windows）/ `| grep`（Linux），确认 `raft_snapshot_send_ratio` 有 peer 标签且不再恒 0（无 peer 时不注册，属现状）。

**验收 / 回滚**

- 上述测试全过；`tcp_transport.h` 字段区缩短约 20 行；回滚单 commit。

---

### 步骤 4：Raft 状态与唯一锁迁入 RaftNode（2 个机械 commit，1–2 天）

> 这是"原子边界"的拆法：**先把字段打包（4a），再把聚合的所有权换给 RaftNode（4b）**。
> 两个 commit 都是**机械替换 + 编译驱动**，不改任何一行控制流；`ReplicaServer` 用一个引用别名继续读写同一块内存、同一把 mutex。

#### 4a：`RaftCore` 聚合打包（仍由 ReplicaServer 持有）

**目标**：把 `ReplicaServer` 里所有 Raft 字段（`tcp_transport.h:439-550` 的 Raft 部分 + 指标对象）搬进 `struct RaftCore`，成员名保持不变。

```cpp
// raft_node.h（S4a 先放在这里，S4b 起作为 RaftNode 的成员类型）
struct RaftCore {
  std::mutex latch_;                 // 原 ReplicaServer::latch_
  RaftState raft_state_;             // S1 之后已是唯一真相
  LogStore log_;
  int commit_index_{0};
  int last_applied_{0};
  int persisted_index_{0};
  bool current_term_committed_{false};
  std::mutex apply_latch_;
  std::vector<int> next_index_;
  std::vector<int> match_index_;
  std::vector<std::chrono::steady_clock::time_point> last_ack_;
  std::chrono::steady_clock::time_point election_deadline_{};
  std::chrono::steady_clock::time_point leader_since_{};
  std::chrono::steady_clock::time_point last_round_{};
  std::chrono::steady_clock::time_point lease_expiry_{};
  int lease_term_{-1};
  bool lease_read_enabled_{false};
  int lease_duration_ms_{150};
  int max_clock_drift_ms_{20};
  int heartbeat_ms_{50};
  int election_timeout_ms_{300};
  std::vector<int> cluster_ports_;
  std::thread raft_thread_;
  std::atomic<bool> raft_stop_{false};
  std::atomic<int> wal_base_index_{0};
  Counter appends_total_, append_rejects_total_, elections_total_, leader_changes_total_;
  Counter propose_failures_total_, wal_compactions_total_;
  Counter lease_renewals_total_, lease_reads_total_, readindex_fallbacks_total_;
  Histogram propose_latency_, wal_append_latency_;
};
```

**改动**：`ReplicaServer` 增加成员 `RaftCore raft_core_;`（先由自己持有），全文件机械替换
`latch_` → `raft_core_.latch_`（70 处）、`log_`/`commit_index_`/… → `raft_core_.xxx`（约 180 处）。

#### 4b：所有权转给 RaftNode（零 body 改动）

| 对象 | 动作 |
|---|---|
| `struct RaftCore` 定义 | 留在 `raft_node.h` |
| `class RaftNode` | 增加 `auto MutableCore() -> RaftCore &`（**private**）+ `friend class ReplicaServer;` |
| `ReplicaServer` 成员 | `RaftCore raft_core_;` → `RaftCore &raft_core_;`，在构造函数初始化列表绑定 `raft_node_->MutableCore()` |
| `ReplicaServer` 构造 | 先 `make_unique<RaftNode>(RaftConfig{id, {}}, RaftDeps{}, RaftMetrics{})`，再绑定引用；声明顺序必须 `raft_node_` 在 `raft_core_` 之前 |
| `SetTransport` / `SetStateMachine` / `SetSnapshotStore` | 在原有两处赋值之外，额外 `raft_node_->SetTransport(...)` / `SetStateMachineHost(...)`（**唯一双写入口**，加注释） |

**依赖回调**：本步 RaftNode 只保存 `RaftDeps`/`RaftMetrics`，不调用（方法还在 Facade）。

**锁 / 线程风险**

- **同一把 mutex 对象**：`raft_core_.latch_` 就是原来的 `latch_`，只是换了所有者；无"两把锁"窗口，无锁序变化。
- 引用生命周期：`raft_core_` 引用绑定到 RaftNode 内部对象，RaftNode 必须常驻（`unique_ptr`，禁止运行期重建）；成员声明顺序保证 `raft_core_` 先于 `raft_node_` 销毁（引用不访问对象，安全）。
- 该引用别名是**过渡态**，只在 S4b–S5d 存在，S5e 必须删除（§4-R1）。
- 机械替换的验证手段是编译器：字段名不变，能编译即说明替换完整；用 `git diff -w` 审阅应只有前缀变化。

**测试命令**

- Windows：`cmake --build build -j 8 --target build-tests`（全量编译是最有效验证）→ 跑关键并发集
- Linux：`bash scripts/linux/ci.sh --quick` + `ctest --test-dir build-linux -R 'LogReplication|Durability|Election|MultiNode|Snapshot|Partition|SymmetricRaft' --output-on-failure`
- TSan（先做 S4 的锁验证基线）：`multi_node_test`、`election_test`、`replication_protocol_test`

**验收 / 回滚**

- 33 个 CI target 全绿；TSan 0 races；`tcp_transport.h` 减少约 60 行字段声明。
- 回滚：4b 单独 revert 即回到"字段仍由 Facade 拥有"，4a 可保留。

---

### 步骤 5：算法方法分 5 个子批迁入 RaftNode（4–6 天）

> 方法迁移的每一批都以"编译通过 + 对应测试绿"为门槛；每批删掉一批 `raft_core_.` 使用，最后 5e 删除引用别名。

#### 5a 观测 / 配置 / 租约（约 140 行）

| 方法 | 当前位置 | 备注 |
|---|---|---|
| `PeerMatchIndex` / `PeerNextIndex` / `PeerLastAckSeconds` | 1699 / 1707 / 1715 | 纯转发 |
| `SetClusterPorts` | 1723-1736 | 搬到 RaftNode；`InvalidateLeaseLocked` + `election_deadline_` 一起 |
| `SetLeaseReadEnabled` / `SetLeaseDurationMs` / `SetMaxClockDriftMs` | 1751 / 1759 / 1764 | 纯转发 |
| `LeaseValid` | 1769-1773 | 纯转发 |
| `GetRole` / `LeaderId` | 1798 / 1803 | 新增 `View()` 一次取齐 |
| `LastApplied` / `CurrentTermCommitted` | 1518 / 1523 | 纯转发 |
| `LogSize` / `InMemoryLogSize` / `CommitIndex` / `Term` | 2512 / 2517 / 2522 / 2527 | 纯转发 |
| `LoadHardState` | 1408-1419 | 顺带把 `hard_state_` 指针交给 RaftNode（`RaftDeps::hard_state`） |
| `WalFsyncCount` | 1451-1453 | 转发到 `deps_.wal_writer->FsyncCount()` |
| 新增观测 | — | `View()`、`NodeId()`、`PeerCount()`、`BaseIndex()` |

**依赖回调**：`RaftDeps::hard_state`、`RaftDeps::wal_writer`。
**锁 / 线程风险**：纯转发，无锁变化。**但 `View()` 必须一次加锁取齐**——`HandleSql`（1499-1516）现在用一次 `scoped_lock` 读 term/leader/role 三字段，拆成三次 getter 会引入"term 已涨、role 还是 leader"的撕裂读（`HandleSql` 501-509 用它们判断是否接单）。
**测试命令**：Windows/Linux 跑 `election_test prevote_test multi_node_test metrics_test partition_test tcp_robustness_test auth_test fault_rpc_test`。
**验收**：`GetRole()/LeaderId()` 的语义不变（`Stats`/`HandleSql` 的回复字段一致）。

#### 5b 持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复（约 220 行）

| 方法 / 逻辑 | 当前位置 | 备注 |
|---|---|---|
| `PersistHardStateLocked` | 2398-2408 | 用 S1 的 `SnapshotHardState()` |
| `CompactWal` | 1431-1449 | 不持 `latch_`（WAL IO）；`wal_base_index_`/`wal_compactions_total_` 跟着走 |
| `AdvanceCommitLocked` / `MajorityIndexLocked` / `ResetElectionDeadlineLocked` | 1835 / 1821 / 1808 | S2 已有纯函数，这里把状态写回 RaftNode |
| `ApplyCommitted` | 1455-1479 | 依赖 `RaftDeps::state_machine_host`；锁结构逐字保留 |
| `InstallSnapshot`（v1 全量） | 1543-1599 | 依赖 `RaftDeps::snapshot_file`；持有 `apply_latch_` + 短暂 `latch_` |
| `RecoverFromWal` 的锁内段 | 1388-1398 | 抽成 `RaftNode::RestoreLog(base_index, base_term, tail)`；`RecoverFromWal` 本体留在 Facade |
| `SnapshotContext` 的 12 个 lambda | 1115-1195 | 改调 §1.4 映射表里的 RaftNode 方法（`OnHigherTerm`/`AdoptLeader`/`OnSnapshotSent`/`ResetLogToBase`/`CompactLogTo` 等） |

**依赖回调**：`state_machine_host`、`snapshot_file`、`wal_writer`、`hard_state`、`persist_errors`。
**锁 / 线程风险（本步最高）**

- `ApplyCommitted` 的"锁内取 `(target, entries)` → 锁外 `host->ApplyBatch` → 锁内 `last_applied_ = max(last_applied_, target)`"结构必须原样保留；任何"为了让 RaftNode 更纯粹"而改成回调/两段式，都会破坏与 `TakeSnapshot`（`SnapshotService::take_latch_` + `StateMachineHost` 锁）的互斥假设（`state_machine_host.h:16-20` 的注释就是这条约束）。
- `PersistHardStateLocked` 现在**在 `latch_` 内**做 `HardState::Save`（tmp + fsync + rename）。不要顺手移到锁外：Raft 的"先落盘再回 ACK"顺序依赖它在锁内与 term/vote 更新同临界区（`Vote` 2454-2462 的顺序保证）。
- legacy `InstallSnapshot` 与 `InstallSnapshotChunk` 是**两套互斥**（`apply_latch_` vs `snapshot_stage_latch_`）。现状如此，本步禁止合并——合并会改变 follower 并发安装时的可见状态。
- `RestoreLog` 只能在 `Start()` 之前调用；不能触发选举/复制，也不能调 `wal_writer_` 的写接口（writer 尚未 `Start`，见 1401-1404 的顺序）。

**测试命令**：`durability_test crash_matrix_test log_recovery_test snapshot_test snapshot_state_test compaction_test chunked_snapshot_test append_batch_test linearizability_test dst_test`；Linux 加 TSan 跑 `durability_test`、`snapshot_state_test`。
**验收**：`snapshot_state_test`（快照/恢复一致性）、`crash_matrix_test`（崩溃点）全过；`RecoverFromWal` 失败路径仍能返回错误字符串。

#### 5c follower 入站（约 170 行）

| 方法 | 当前位置 | 备注 |
|---|---|---|
| `Vote` | 2410-2464 | PreVote 分支不动；`PersistHardStateLocked` 失败回滚 `voted_for_`（2455-2458）必须保留 |
| `Apply`（改名 `AppendEntries`） | 2533-2642 | `apply_latch_` 归属；WAL 组提交在锁外；结尾 `ApplyCommitted()` |

**依赖回调**：`wal_writer`、`hard_state`、`state_machine_host`。
**锁 / 线程风险**：`Apply` 全程持 `apply_latch_`，内部只短持 `latch_`；WAL fsync 在 `latch_` 外（2608-2626）——这个"锁外落盘"必须保留，否则慢盘会把选举/心跳一起拖死。`Apply` 最后对 `commit_index_` 的推进用 `std::min(leader_commit, log_.LastIndex())`（2633-2635），别改成 `last_applied_`。
**测试命令**：`replication_protocol_test durability_test election_test prevote_test partition_test tcp_robustness_test auth_test`。
**验收**：`replication_protocol_test`（畸形输入/回退）全过；`tcp_robustness_test` 重复 20 次无失败。

#### 5d leader 循环与客户端路径（约 500 行）

| 方法 | 当前位置 | 备注 |
|---|---|---|
| `RaftLoop` | 1848-1894 | 10ms sleep、CheckQuorum 宽限 `3 × election_timeout`、心跳节奏逐字保留 |
| `StartElection` | 1896-2091 | PreVote 两阶段、先落盘再拉票、no-op 提交、失败回退 role |
| `ReplicateOnce` | 2093-2194 | 锁内组请求、锁外 RPC、`SendSnapshotToPeer` 在锁外（2176-2181） |
| `Propose` | 2196-2270 | 10s 上限 / 1ms 轮询；成功返回前 `ApplyCommitted()` |
| `Query` | 2272-2396 | ReadIndex + lease 快路径；2s apply 等待 |
| `StartRaft` / `StopRaft` | 1775-1788 | 改名 `Start()`/`Stop()`；幂等；`joinable()` 判定保留 |

**依赖回调**：`transport`、`snapshot_service`、`wal_writer`、`hard_state`、`state_machine_host`。
**锁 / 线程风险**

- `ReplicateOnce` **绝不能在持 `latch_` 时调 `snapshot_service_->SendToPeer`**：`SendToPeer` 会发 RPC 并在高 term 回复时回调 `on_higher_term`（内部再取 `latch_`）→ 持锁调用 = 自锁死。现有代码在 2133 释放锁后才做（2176-2181），迁移后必须保持。
- `Stop()` 与 `RaftLoop` 的 `stop_` 检查：现有实现 `raft_stop_` 是 `std::atomic<bool>`，`Start()` 前先 `store(false)`（1779）；`Stop()` 先置 true 再 join（1784-1787）。逐字保留，不要改成 condition_variable（会改变唤醒时序）。
- `Propose` 的等待循环里会调 `ReplicateOnce()`（2255）——即"客户端线程驱动复制"，不是 Raft 线程；`latch_` 在循环中反复获取/释放。保持。
- `Query` 的 `LastApplied()` 轮询（2383-2391）跨线程读 `last_applied_`，必须走加锁 getter（现有 `LastApplied()` 1520 就是加锁的）。
- lease 条件（1771-1772、2302、2372-2373）四段判断互相依赖，禁止合并简化。
- 若 S3 的"`snapshot_send_latency` 去重"没做，`ReplicateOnce` 迁入后需要在 `RaftMetrics` 里加 `Histogram *snapshot_send_latency` 借用指针；**不要**让 RaftNode 自己 new 一个 Histogram（指标地址会与 Facade 注册的脱钩）。

**测试命令**：全量 CI 33 个 target（Windows 构建 + Linux ctest）；TSan 跑 `multi_node_test election_test dst_test symmetric_raft_test cluster_faults_test`；压测 `tcp_robustness_test --gtest_repeat=20 --gtest_shuffle`。
**验收**：`symmetric_raft_test`（真实多节点选主/故障切换/重启追平）通过；`multi_node_test.LeaderNoopCommitsBeforeRead` 连续 10 次不超时（该用例在 `11_Phase1-6检查与剩余问题.md` §7.3 记录过偶发超时，属时序敏感点）。

#### 5e 解散 `RaftCore`（收尾）

| 对象 | 动作 |
|---|---|
| `RaftNode::MutableCore()` / `friend class ReplicaServer` | 删除 |
| `ReplicaServer::raft_core_` 引用成员 | 删除；剩余引用点改为 `raft_node_->...`（编译器驱动） |
| `RaftNode` 内部 | `core_.x` → 直接成员 `x`（仅 `raft_node.h/.cpp` 内，约 300 处，机械） |

**测试命令**：全量；**验收**：`tcp_transport.h/cpp` 不再出现 `RaftCore`，`grep 'raft_core_'` 为空。

---

### 步骤 6：Facade 定型 + 单测 + 全量验证与收口（2–3 天）

**目标**：把 `ReplicaServer` 固定成"网络 + 装配 + SQL + 转发"的 Facade；补齐 RaftNode 的独立单测；完成等价性验证与文档同步。

**改动清单**

| 对象 | 动作 |
|---|---|
| `ReplicaServer` 头文件 | 删除私有 Raft 方法声明（`tcp_transport.h:425-434, 565-571`）与残留字段；保留 61 个公有方法 + `auto Raft() -> RaftNode *` 访问器 |
| `ReplicaServer` 实现 | 每个旧方法一行转发（§3）；`Shutdown`/`Stats`/`HandleSql`/`SetMetrics` 例外（组合逻辑） |
| 新测试 `test/replica/raft_node_test.cpp`（扩展） | 用 `InMemoryRaftTransport`（`in_memory_raft_transport.h`）驱动 3 个 `RaftNode`：选举、复制、commit、ReadIndex、PreVote、CheckQuorum；依赖指针传 `nullptr` 验证"内存模式"（对应 `hard_state_/wal_writer_ == nullptr` 的现有语义） |
| 新测试 `test/replica/replica_facade_test.cpp` | 61 个 API 的 smoke；`ReplicaServer probe{0, port}` 未配置构造 + `Start/Stop/Shutdown` 幂等；setter 顺序无关（参考 `symmetric_raft_test.cpp:96-103` 与 `chunked_snapshot_test.cpp:342-349` 两种顺序）；`Facade 观测值 == raft_node_->观测值` |
| `scripts/linux/ci.sh` | `TARGETS` 补 6 个：`raft_state_test`、`raft_node_test`、`replica_facade_test`、`transport_port_test`、`sql_replica_service_test`、`log_recovery_test`（当前已有 33 个，见 §0.1） |
| `scripts/linux/check_layers.sh` | 核心头清单加 `src/include/replication/raft_node.h`（禁止反向依赖 harness） |
| 文档 | `00_总纲.md` 表格补 12；`11_Phase1-6检查与剩余问题.md` §4.3 改为 ✅ 并记录行数/用例数；本文档回填实际数字 |

**依赖回调**：最终形态见 §1.4；不再有过渡回调。

**锁 / 线程风险**

- 新增单测会**多线程直接调 `RaftNode`**（无 socket）：必须用 `InMemoryRaftTransport` 的 handler 语义（默认成功，`in_memory_raft_transport.h:29-72`），不要复用 `TcpTransport`（端口冲突 + 慢）。
- `ReplicaServer` 的 `SetMetrics` 仍由 Facade 注册（保持指标名/label 不变），RaftNode 只暴露 `const Counter* / const Histogram*`；注册发生在 `StartRaft()` 之后（`tools/bustub-replica/main.cpp:270, 287`），gauge 回调会并发读 → 必须走到加锁 getter。
- 独立 `RaftNode` 的 `Start/Stop` 顺序：测试里 `nullptr` 依赖 + 单节点 `peer_ports{self}` 可选举（`MajorityIndex` n=1），但 `Propose` 需要提交 → 单节点 commit 走 `cluster_ports_.size()/2+1 = 1`，与现有单节点行为一致。

**测试命令**

- Windows：`cmake --build build -j 8 --target build-tests`，再逐个跑 37 个复制层测试（或至少 §5 表里的集合）。
- Linux：`cmake --build build-linux -j16 --target build-tests && ctest --test-dir build-linux -j8 --output-on-failure`；`bash scripts/linux/ci.sh --quick`；完整 `bash scripts/linux/ci.sh`（ASan/TSan/UBSan/Valgrind/coverage）。
- 端到端：`bash scripts/linux/run_demo.sh`、`./build-linux/bin/raft-cluster-demo --base-port 18701`、`bash scripts/linux/verify_backup.sh`、`bash scripts/linux/verify_p4.sh 23000`、`bash scripts/linux/verify_p5.sh 24200`。
- 等价性：拆分前/后各抓一次 `/metrics`（`raft_*` 名称集合 diff 为空）、`propose_latency_seconds` 的 count/sum 量级、`wal_fsync_total` 计数（同写入量下不显著变化）。

**验收 / 回滚**

- `ReplicaServer` 代码量：`tcp_transport.cpp` 从 3423 → 预计约 2300 行（Wire 编解码约 640 行 + `TcpTransport` 客户端约 570 行 + Facade/Server 约 700 行 + 工具函数）；`ReplicaServer` 类字段数减少约 40 个。
- **不达标不算完成**：任一现有测试文件被改动（除新增测试）、指标名变化、`Shutdown` 语义变化。

---

## 3. ReplicaServer 兼容 Facade 方案

### 3.1 目标类形态

```cpp
// tcp_transport.h（S6 之后）：ReplicaServer 只做"拥有组件 + 转发 + 服务端"
class RaftNode;          // 前向声明，避免 include raft_node.h 到大量消费者
class SnapshotService;

class ReplicaServer {
 public:
  ReplicaServer(int id, int port);
  ~ReplicaServer();                       // 调 Shutdown()，保持幂等

  // 61 个旧公有方法全部保留：32 个转发 RaftNode / 5 个转发 SnapshotService / 24 个保留
  // 新代码入口：
  auto Raft() -> RaftNode * { return raft_node_.get(); }

 private:
  // ---- 拥有的组件（声明顺序 = 析构逆序，RaftNode 最先创建、最后销毁）----
  std::unique_ptr<RaftNode> raft_node_;        // 内部持有 RaftCore（状态 + latch_）
  std::unique_ptr<SnapshotService> snapshot_service_;

  // ---- Facade 仍拥有的依赖（借给 RaftNode 的裸指针）----
  std::unique_ptr<WalWriter> wal_writer_;
  std::unique_ptr<StateMachineHost> state_machine_host_;
  SnapshotStore *snapshot_store_{nullptr};
  SnapshotFile *snapshot_file_{nullptr};
  HardState *hard_state_{nullptr};
  RaftTransport *transport_{nullptr};
  SqlHandler sql_handler_;
  std::atomic<int> persist_errors_{0};

  // ---- 网络/服务端字段（原 495-517）----
  int id_; int port_; std::string bind_address_;
  std::mutex latch_network_;                    // 原 latch_ 中与网络/鉴权相关的少量使用
  ...
};
```

### 3.2 61 个公有方法归属表

**A. 转发到 `RaftNode`（32 个）**

| 方法 | 目标 | 备注 |
|---|---|---|
| `StartRaft` / `StopRaft` | `RaftNode::Start()` / `Stop()` | 名字保留 |
| `LogSize` / `InMemoryLogSize` / `CommitIndex` / `Term` / `LastApplied` / `CurrentTermCommitted` | 同名观测 | 一行转发 |
| `GetRole` / `LeaderId` | 同名 | 一行转发 |
| `PeerMatchIndex` / `PeerNextIndex` / `PeerLastAckSeconds` | 同名 | 一行转发 |
| `LeaseValid` / `LeaseReads` / `LeaseFallbacks` | 同名 | 后两者返回计数 |
| `SetLeaseReadEnabled` / `SetLeaseDurationMs` / `SetMaxClockDriftMs` | 同名 | 装配期 |
| `SetHeartbeatMs` / `SetElectionTimeoutMs` | 同名 | 装配期（测试常改） |
| `SetClusterPorts` / `SetTransport` | 同名 | `SetTransport` 同时更新 Facade 自己的指针（双写点） |
| `SetHardState` / `LoadHardState` | 同名 | 指针只交给 RaftNode |
| `Vote` / `InstallSnapshot` | 同名 | 入站 RPC |
| `Propose` / `Query` | 同名 | 客户端路径 |
| `CompactWal` / `WalFsyncCount` / `SetSnapshotFile` | 同名 | `SetSnapshotFile` 只为 legacy 安装服务 |

**B. 转发到 `SnapshotService`（5 个）**

| 方法 | 目标 |
|---|---|
| `TakeSnapshot` | `SnapshotService::TakeSnapshot()`（已有） |
| `SnapshotIndex` / `SnapshotBytes` | `Index()` / `Bytes()`（已有） |
| `SetSnapshotChunkBudget` | `SetChunkBudget()`（已有） |
| `InstallSnapshotChunk` | `InstallChunk()`（已有） |

**C. 保留在 Facade（24 个）**

| 方法 | 理由 |
|---|---|
| `Start` / `Stop` / `Shutdown` / `ConnectionCount` / `SetMaxConnections` / `MaxConnections` / `RejectedCount` / `RequestCount` / `SetBindAddress` / `SetAuthToken` / `SetFaultInjectionEnabled` / `SetPeerFaults` / `Stats` | socket、连接生命周期、鉴权、背压、诊断 |
| `SetWalStorage` / `SetWalFile` / `RecoverFromWal` | 存储装配与恢复编排（内部调 `RaftNode::RestoreLog`） |
| `SetStateMachine` / `SetSnapshotStore` / `SetSqlHandler` / `HandleSql` | 组件所有权 + SQL 处理（`HandleSql` 用 `RaftNode::View()` 做 term/role 校验） |
| `SetMetrics` | 指标注册（保持名称/label 不变；指针来自 RaftNode/SnapshotService/自身） |
| `PersistErrors` | 共享 `std::atomic<int>`，SnapshotService 也加它 |
| `Id` / `Port` | 身份 |

### 3.3 转发实现规则（逐条强制执行）

1. **一行转发**：`return raft_node_->X(...);`；不得在 Facade 里缓存结果或补默认值。
2. **语义逐字保持**：`ProposeReply/QueryReply` 的 `term/leader_id/index` 不许"顺手规范化"。
3. **Facade 不持锁调 RaftNode**：Facade 的 `latch_network_` 与 `RaftNode::latch_` 不允许形成顺序；需要组合两次观测的地方用 `RaftNode::View()`。
4. **装配双写点唯一**：`SetTransport`/`SetStateMachine`/`SetSnapshotStore`/`SetHardState` 是"同时更新 Facade 与 RaftNode"的唯一入口，加行内注释 `// wiring: keep both in sync`。
5. **`Shutdown()` 顺序不变**：`raft_node_->Stop()` → `Stop()`（join workers）→ `wal_writer_->Stop()`；返回后不再有后台线程碰 WAL。
6. **`Start()` 不依赖 Raft**：`ReplicaServer probe{0, port}` 只 `Start()` 的用法（测试/端口探测）必须继续可用；`raft_node_` 在构造时就存在（空配置），`StartRaft()` 才起 Raft 线程。
7. **`SetMetrics` 时机不变**：允许在 `StartRaft()` 之后调用；gauge lambda 只读、内部加锁。
8. **不新增格式化/日志**：拆分期禁止在转发层加 `LOG`/`Logger::Event`，否则日志顺序会变（部分测试/脚本按日志判读）。

### 3.4 生命周期与停机顺序

```text
构造：
  ReplicaServer ctor
    → raft_node_ = make_unique<RaftNode>(RaftConfig{id, {}}, {}, {})   // 允许全 nullptr 依赖
    → snapshot_service_ = make_unique<SnapshotService>()
    → 用 raft_node_ 的方法构造 SnapshotContext（12 个 lambda）→ snapshot_service_->SetContext()

装配（现有调用顺序都必须可用）：
  SetWalStorage → SetStateMachine → SetSnapshotStore → SetClusterPorts → SetElectionTimeoutMs
  → SetHeartbeatMs → SetHardState → RecoverFromWal → LoadHardState → SetTransport → Start → StartRaft → SetMetrics
  （测试里还有 SetTransport 在 Start 之后、StartRaft 之前的顺序：chunked_snapshot_test.cpp:405-406）

停机：
  Shutdown(): raft_node_->Stop()  → 不再选举/心跳/清理
              Stop()              → 关监听 + join 所有 worker（此后无入站 RPC）
              wal_writer_->Stop() → 排空队列并 join IO 线程
  析构：workers_/connections_ → snapshot_service_ → state_machine_host_ → raft_node_ → wal_writer_（逆声明序）
```

### 3.5 兼容性验证（不改现有测试）

| 验证 | 手段 |
|---|---|
| 21 个测试文件 + 2 个工具**零改动**通过 | 直接复用现有套件；拆分 commit 里不得出现 `test/`、`tools/` 的修改（新增测试除外） |
| 未配置构造 / 部分配置 | `ReplicaServer probe{0, port}` + `Start()`；`election_test.cpp:29-37` 的 `PickFreePort` 就是这条 |
| setter 顺序 | `symmetric_raft_test.cpp:96-103`（先 WAL/hard state/Recover 再 ClusterPorts）与 `chunked_snapshot_test.cpp:342-349`（先 StateMachine/SnapshotStore 再 ClusterPorts）两种顺序都要过 |
| 幂等停机 | `chunked_snapshot_test.cpp:392-394`（`StopRaft()` 后 `reset()` 再析构）、`Stop()` 幂等保护（1248-1256） |
| Wire/磁盘格式 | 不触碰 `Encode*/Decode*`、WAL/Snapshot 文件格式；golden 不变 |
| 指标 | `metrics_test.cpp:192-227` 的指标存在性/数值断言全过 |

### 3.6 弃用与迁移路径

- 旧 61 个方法**不标 `[[deprecated]]`**（会在 CI 里产生大量警告），至少保留到 Phase 5 `ReplicaApp` 落地。
- 新代码（未来 `ReplicaApp`/`ReplicaBuilder`）通过 `ReplicaServer::Raft()`、`snapshot_service_` 访问器拿组件；Facade 只在 `main.cpp`/测试期存在。
- Phase 5 时 `ReplicaServer` 可整体包一层 `std::unique_ptr<ReplicaApp> app_`，本轮**不做**（两个 Facade 同时存在会让兼容性验证翻倍）。

---

## 4. 为什么不能一次改完（12 条风险，带证据）

| # | 风险 | 证据 | 后果 | 缓解（对本方案） |
|---|---|---|---|---|
| R1 | **唯一 Raft 锁是原子边界**：字段与 `latch_` 必须同时搬家，否则出现"两把锁/两个真相" | `latch_` 70 处、4 个状态字段 ≈137 处引用（§0.1） | 一次性搬 1000+ 行时，中间状态不可编译、不可测试；错误无法二分定位 | S4a/S4b 用"聚合 + 引用别名"把边界切成两个机械 commit；S5 再逐批搬方法 |
| R2 | **锁序不变量会被无声破坏** | 7 条不变量（§1.6）：`apply_latch_ → latch_`、快照锁 → `latch_`、`latch_` 内禁 RPC/host/WAL、`View()` 一致性 | 死锁（自锁/交叉）或 TSan race；Windows 上无 TSan，问题只在 Linux CI 或线上暴露 | 每步把 §1.6 抄进代码注释；S4/S5 每批跑 TSan；重点检查 `ReplicateOnce` 的 `SendSnapshotToPeer` 必须在锁外（2176-2181） |
| R3 | **生命周期/所有权是隐式契约**，RaftNode 依赖全是借来的裸指针 | `state_machine_host_`(unique_ptr)、`snapshot_service_`(unique_ptr)、`wal_writer_`(unique_ptr)、`hard_state_`(裸)、`transport_`(裸) 分别由不同 setter 注入 | 漏更新一处 → 悬垂/UB；`Shutdown()` 顺序错 → 后台线程碰已析构的 WAL | S4b 只搬状态、依赖仍在 Facade；S6 单测覆盖"全 nullptr 构造"；`Shutdown` 顺序写进 Facade 注释（§3.4） |
| R4 | **头文件循环依赖**：`tcp_transport.h` 定义消息结构体，`RaftNode` 既要这些类型又要被 `tcp_transport.h` 持有 | `in_memory_raft_transport.h:11`、`client_transport.h:7`、`snapshot_service.cpp:14` 都靠 include `tcp_transport.h` 拿结构体 | 直接 include → 循环；只前向声明 → `ProposeReply` 等值返回类型不完整，编译失败 | S2 先抽 `raft_messages.h`；`raft_node.h` 只前向声明 + cpp include；`check_layers.sh` 加白名单校验 |
| R5 | **指标对象地址/注册时机**：`MetricsRegistry` 长期持有 `Counter*/Histogram*` 与 lambda | `metrics.h:69-90` 只存指针；`main.cpp:270` 先 `StartRaft()`、`:287` 才 `SetMetrics()` | RaftNode 被重建/指标对象搬进临时对象 → 注册指针悬垂；gauge 并发读撕裂 | 指标对象仍由 Facade 拥有（`RaftMetrics` 借指针，仿 `SnapshotMetrics`），RaftNode 常驻不重建 |
| R6 | **Apply/快照的互斥语义**：快照必须是"某确定下标的完整状态" | `state_machine_host.h:16-20`；`ApplyCommitted` 1455-1479 的三段结构；`SnapshotService::TakeSnapshot` 通过 `take_latch_` + host 锁 | 半新半旧快照 = 恢复后状态错乱；这类 bug 很难在单测暴露 | 逐字保留三段结构；禁止把 Apply 改成回调或"纯 RaftNode 不碰状态机"；`snapshot_state_test` 验收 |
| R7 | **持久化顺序 = 正确性**：`PersistHardStateLocked` 在锁内 fsync；WAL 先 fsync 再 ACK | `Vote` 2454-2462 注释；`Apply` 2608-2626 锁外落盘；`HardState` 注释（`hard_state.h:20-32`） | 把 fsync 移出锁 → 可能发出"未落盘的票/ACK"；崩溃后一任期两 leader | 纯移动，不改 fsync 位置；`durability_test`/`crash_matrix_test` 验收 |
| R8 | **恢复路径有严格前置**：`RecoverFromWal` 必须在 `StartRaft` 与 `WalWriter::Start` 之前 | `tcp_transport.cpp:1401-1404` 注释；测试顺序 `symmetric_raft_test.cpp:96-103` | writer 与恢复并发访问同一文件；恢复后又被选举覆盖 | `RestoreLog` 文档注明"必须在 Start() 前"；`RecoverFromWal` 留在 Facade（不放 Raft ctor） |
| R9 | **时序常量/节奏不可"顺手整理"**：10ms 循环、1ms 轮询、10s Propose、2s Query、500ms 快照节流、`3×` CheckQuorum 宽限、PreVote 两阶段、no-op 提交 | 1850、2256、2235、2382、`snapshot_service.cpp:134`、1870、1902-1973、2044-2083 | 任何一处变化都可能让 `LeaderNoopCommitsBeforeRead` 这类时序敏感用例偶发失败（`11_Phase1-6检查与剩余问题.md` §7.3 已记录一次） | "纯移动"原则 + 逐字 diff 审查；S5d 后连续 10 次压测 |
| R10 | **测试面大**：21 个测试文件 + 2 个工具直接 `new ReplicaServer` | §0.1；构造点文本级 12 处（实际实例更多） | 改签名/生命周期 → 大面积编译失败，容易"顺手改测试"掩盖回归 | 保留 61 个公有方法（§3.2）；commit 里禁止改现有测试 |
| R11 | **双构建 + TSan 只在 Linux**：Windows 用 `build/`（MinGW），WSL 用 `build-linux/` | `HOW_TO_RUN.md` §7；`scripts/linux/ci.sh:151-161` | 只在 Windows 编译通过就以为锁没问题；或跑的是旧二进制 | 每步 Windows 构建 + Linux ctest；S4/S5 必须跑 `build-tsan`；文档记录两条命令 |
| R12 | **现有影子状态/死字段会污染迁移** | `RaftState` 15 写 0 读；13 个死快照字段；`raft_snapshot_send_ratio` 恒 0 | 直接搬 → 新类里同时存在"真状态"和"影子状态"，后续再拆更难 | S1/S3 先还债（顺序不可与 S4 交换） |
| R13 | **两套快照安装互斥不一致**（`apply_latch_` vs `snapshot_stage_latch_`）是历史现状 | `InstallSnapshot` 1544 vs `SnapshotService::InstallChunk` `snapshot_service.cpp:258` | 拆分时"统一"成一套 = 行为变化，且难验证 | 本方案**不改**；仅记录下来，留作 Phase 6 单独决策（§6-1） |

**一句话**：不是"工作量太大"，而是**中间状态不可测试**、**错误不可二分**、**时序等价无法用失败定位**。所以 S1–S3 准备、S4 机械切分、S5 分组迁移、S6 全量等价验证，是能在每一步都拿到"绿点"的最短路径。

---

## 5. 每步验证矩阵（汇总）

| 步骤 | Windows 构建 | Linux 测试 | 额外 |
|---|---|---|---|
| S1 | `raft_state_test` 等 6 个 target | ctest `RaftStateTest\|ElectionTest\|PreVoteTest\|MultiNodeTest\|DurabilityTest` | `grep` 残留字段 == 0 |
| S2 | `raft_node_test` 等 | ctest `RaftNodeTest\|ElectionTest\|MultiNodeTest\|PartitionTest` | `check_layers.sh` |
| S3 | `metrics_test` 等 5 个 | ctest `MetricsTest\|ChunkedSnapshot\|SnapshotState\|CompactionTest\|SnapshotTest` | `/metrics` 中 ratio 非恒 0 |
| S4 | `build-tests` 全量编译 | `ci.sh --quick` | TSan 基线（`multi_node`/`election`/`replication_protocol`） |
| S5a | `election/prevote/multi_node/metrics/partition/tcp_robustness/auth/fault_rpc` | 同左 | `HandleSql` 一致性抽查 |
| S5b | `durability/crash_matrix/snapshot/snapshot_state/compaction/chunked_snapshot/append_batch/linearizability/dst` | 同左 | TSan `durability`、`snapshot_state` |
| S5c | `replication_protocol/durability/election/prevote/partition/tcp_robustness/auth` | 同左 | `tcp_robustness --gtest_repeat=20` |
| S5d | 全量 33 target | 全量 ctest | TSan 5 个；`symmetric_raft_test` + 10 次压测 |
| S6 | 全量 37 个复制层测试 | `ci.sh` 全量（ASan/TSan/UBSan/Valgrind/覆盖率）+ demo 脚本 | `/metrics` 名称 diff 为空；行数指标 |

**建议节奏**：S1+S2+S3 可两天内完成并独立合入；S4 单独一天（两个机械 commit）；S5 按 5a→5b→5c→5d→5e 顺序分五天合入（5b/5c/5d 之间必须串行，因为它们共享 `latch_` 语义）；S6 两到三天。总计约 **9–13 个工作日**（不含 ReplicaConfig/Builder）。

---

## 6. 未决问题（需要拍板，本文只给建议）

1. **legacy `InstallSnapshot` 最终归属**：本文建议 S5b 先搬进 RaftNode（纯移动，v1 路径保命），Phase 6 再下沉到 SnapshotService 并统一 `apply_latch_`/`stage_latch_`。不要在 S5 顺手合并两套互斥（R13）。
2. **指标注册归属**：本文建议**仍由 Facade 注册**，RaftNode 只暴露 `const Counter*/Histogram*`（最小行为差）；若追求内聚可改 `RaftNode::RegisterMetrics(registry, label)`，但要新增"指标名清单"测试防漂移。
3. **装配期 setter 的锁**：现有 setter（`SetStateMachine` 1489、`SetSnapshotStore` 1481、`SetTransport` 1738、`SetAuthToken` 1746）用 `latch_` 只是保护指针赋值。拆分后建议 Facade 用独立的 `latch_network_`（或断言"只在 Start 前调用"），但 `chunked_snapshot_test.cpp:405` 存在 `Start()` 之后 `SetTransport` 的用法 → **不能改成 assert-only**。
4. **`snapshot_send_latency` 双重观测**：建议 S3 只留 SnapshotService 内一次（指标数值会变，无测试断言具体值）。
5. **`raft_snapshot_send_ratio` 去留**：无任何测试/脚本引用；建议修（`SendProgress`）而不是删，保持指标面完整。
6. **`WalWriter` 是否抽 Port**：本文按"直接借 `WalWriter*`"设计（改动最小）；Phase 5/6 若要 Ports & Adapters，再加 `RaftWalPort`（`Append/AppendBatch/RewindTo/ResetAtBase/TruncateStorage/FsyncCount`）。
7. **`ReplicaServer` 行数目标**：拆分后约 2300 行（Wire 约 640 + `TcpTransport` 客户端约 570 + Facade/Server 约 700 + 工具函数）；`10_PortsAdapters具体改造方案.md` 里"下降 ≥50%"的口径需要按"类实现量"而非"文件行数"重算，否则达不到。
8. **Windows 上 TSan 不可用**：锁正确性的最终判据是 WSL `build-tsan`，Windows 侧只能保证编译与功能测试。

---

## 7. 附录：当前方法 → 目标归属速查

| 当前方法（定义行） | 目标 |
|---|---|
| `ReplicaServer::ReplicaServer` 1114-1207 | 保留（重写为组件装配 + SnapshotContext 接线） |
| `~ReplicaServer` 1209-1213 / `Start` 1215 / `Stop` 1248 / `ConnectionCount` 1293 | 保留（网络） |
| `RecoverFromWal` 1298-1406 | 保留；锁内段 → `RaftNode::RestoreLog` |
| `LoadHardState` 1408-1419 | → RaftNode |
| `SetWalStorage` 1421 / `SetWalFile` 1429 | 保留（拥有 WalWriter） |
| `CompactWal` 1431-1449 / `WalFsyncCount` 1451-1453 | → RaftNode |
| `ApplyCommitted` 1455-1479 | → RaftNode（锁结构不变） |
| `SetSnapshotStore` 1481 / `SetStateMachine` 1489 | 保留（+ 双写 `SetStateMachineHost`） |
| `TakeSnapshot` 1497 / `SnapshotIndex` 1528 / `SnapshotBytes` 1530 | → SnapshotService（已有） |
| `HandleSql` 1499-1516 | 保留（用 `RaftNode::View()`） |
| `LastApplied` 1518 / `CurrentTermCommitted` 1523 | → RaftNode |
| `LoadSnapshotForSend` 1532 / `SendSnapshotToPeer` 1537 / `InstallSnapshotChunk` 1539 | → SnapshotService（已有） |
| `InstallSnapshot` 1543-1599 | → RaftNode（v1 legacy，S5b） |
| `SetSnapshotFile` 313 / `SetSqlHandler` 319 / `SetHardState` 349 | 保留（指针转交 RaftNode） |
| `SetMetrics` 1601-1697 | 保留（指针来源改为 RaftNode/SnapshotService） |
| `PeerMatchIndex` 1699 / `PeerNextIndex` 1707 / `PeerLastAckSeconds` 1715 | → RaftNode |
| `SetClusterPorts` 1723-1736 | → RaftNode |
| `SetTransport` 1738-1744 | → RaftNode（+ 保留 Facade 指针） |
| `SetAuthToken` 1746-1749 | 保留 |
| `SetLeaseReadEnabled` 1751 / `SetLeaseDurationMs` 1759 / `SetMaxClockDriftMs` 1764 / `LeaseValid` 1769 | → RaftNode |
| `StartRaft` 1775 / `StopRaft` 1783 | → RaftNode（`Start/Stop`） |
| `Shutdown` 1790-1796 | 保留（编排顺序不变） |
| `GetRole` 1798 / `LeaderId` 1803 | → RaftNode |
| `ResetElectionDeadlineLocked` 1808 / `MajorityIndexLocked` 1821 / `AdvanceCommitLocked` 1835 | S2 抽纯函数，S5b 迁状态 |
| `RaftLoop` 1848 / `StartElection` 1896 / `ReplicateOnce` 2093 | → RaftNode |
| `Propose` 2196 / `Query` 2272 | → RaftNode |
| `PersistHardStateLocked` 2398 / `Vote` 2410 | → RaftNode |
| `SetPeerFaults` 2466 / `Stats` 2481 / `ReapWorkers` 2499 | 保留 |
| `LogSize` 2512 / `InMemoryLogSize` 2517 / `CommitIndex` 2522 / `Term` 2527 | → RaftNode |
| `Apply` 2533-2642 | → RaftNode（改名 `AppendEntries`） |
| `ServeLoop` 2644 / `ServeConnection` 2689 | 保留（转发到 RaftNode/SnapshotService） |
| `TcpTransport` 全部（2857-3423） | **不动**（本次范围内零改动） |
| Wire 编解码（441-1085） | **不动**（只把消息结构体搬到 `raft_messages.h`） |

---

## 8. 本文的边界

- 未修改任何源文件、测试、构建脚本；所有行号基于当前工作区（2026-11-26）。
- 行号可能随其它改动漂移；以方法名/字段名为准，行号仅用于快速定位。
- 本文不覆盖：`ReplicaConfig/ReplicaBuilder/ReplicaApp`（Phase 5）、`ObjectStore`（Phase 6）、Wire 格式演进、SQL 命令版本协商——这些与 RaftNode 拆分正交，拆完后再做。
