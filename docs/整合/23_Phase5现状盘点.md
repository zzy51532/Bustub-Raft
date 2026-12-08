# 23 Phase5 现状盘点（ReplicaConfig / ReplicaBuilder / ReplicaApp 前置只读盘点）

> **性质**：只读盘点。未修改任何源码、CMake、脚本或构建产物；仅新增本文档。
> **基线**：当前工作树（Phase4 完成报告 R6_after + T17/T18 补验之后）。
> **盘点时间**：2026-11-27 21:00–21:20（Asia/Shanghai）。
> **Phase5 定义来源**：`docs/整合/10_PortsAdapters具体改造方案.md:640-659`（新增 `replica_config.h` / `replica_builder.*` / `replica_app.*`）、`docs/整合/11_Phase1-6检查与剩余问题.md:173-190`（"`ReplicaConfig` + `ReplicaBuilder` + `ReplicaApp`；main 只做参数解析"）。
> **行号口径**：全部以当前树为准。关键文件长度：`tcp_transport.h` 660、`tcp_transport.cpp` 2463、`raft_node.h` 599、`raft_node.cpp` 1557、`snapshot_service.h` 143、`snapshot_service.cpp` 435、`tools/bustub-replica/main.cpp` 430、`tools/replicationd/replicationd.cpp` 538、`config.h` 51、`startup.h` 45、`startup.cpp` 161。
> **Phase4 残留口径**：`docs/整合/17_Phase4后续执行计划.md` 的 T09/T14 任务卡（§T09 `:467-481`、§T14 `:483-493`）与 `docs/整合/20_Phase4完成报告.md:267-285`（§6 残余风险，R-T09-01..03 / R-T14-01）。

## 0.0 Phase 5 最终状态回填（2026-11-28 02:40）

> 本文是 Phase 5 **开工前的只读盘点**（2026-11-27 21:00–21:20）。Phase 5 已由 P0 + S1–S7 完成，
> 最终状态见 [`24_Phase5完成报告.md`](24_Phase5完成报告.md)；下文的"现状"保留盘点时点，便于对照计划是否被采纳。

| 盘点结论（本文） | Phase 5 实际采纳 |
|---|---|
| 全仓已有 `bustub::replication::ReplicaConfig`（`config.h:26`），doc10 新建 `replica_config.h` 会同名/双源（§0.3） | ✅ 采纳：**只扩展 `config.h`**，27 字段（14 旧 + 13 新），不做新头文件 |
| 依赖方向 `bustub_replica → replication`，组合根不能放 `src/replication/`（§0.4） | ✅ 采纳：Builder/App 放 `src/bustub_replica/`；`check_layers.sh` 第 3 条规则固化 |
| `ReplicaServer` 公有 20 个 Set\* + 61 API，测试侧大量裸调（§1） | ✅ 采纳：**`ReplicaServer` 零改动**；Builder 只在装配期调用 setter；24 个既有测试文件继续旧路径 |
| `main.cpp` 430 行、12 段启动顺序、6 处 `shutdown_and_fail` 早退（§2） | ✅ 采纳：main **76 行**，顺序下沉 Builder、模式下沉 App::Run，RAII 取代 `shutdown_and_fail` |
| `metrics` 声明晚于 server 违反 C15-9（§0.7） | ✅ 采纳：registry/HTTP/server 生命周期由 `ReplicaApp` 统一拥有 |
| 无统一嵌入式/测试入口（§6.2） | ✅ 采纳：`ReplicaBuilder`（流式 With\* + 14 阶段 Build）+ `replica_embedded_test` 3 例 |
| 测试侧无共享 harness、Start 后 setter 至少 3 文件/10 调用点（§0.8） | ✅ 采纳：新测试走 Builder/App；旧测试不动；`replica_no_setter_after_start_test` 锁死 App 无 Set\* 面 |
| T09/T14 未执行（§0.10） | ✅ P0 先收口（8 文件冻结），再冻结 S1 基线（哈希链 8/8 互证） |

**结果**：最终 `ci.sh TARGETS` 46 / 每构建 283 用例；main 430→76；全量 CI 14/14 PASS；coverage 83.7% 行 /
93.6% 函数；Windows 4 例经 S7 后测试侧修复（2 target ×3 轮绿）。详见 doc24。


## 0. 结论速览（Phase5 直接相关）

1. `ReplicaServer` 公有 **Set\* 共 20 个**（`src/include/replication/tcp_transport.h:234-382`），其中 **9 个**在 `Start()` 之后调用只打告警（`setter_after_start`）不改行为，**11 个**连告警都没有；**没有一个** setter 会拒绝运行期调用或返回失败。
2. 装配面仍然完全手工：`main.cpp` 用 9 个 setter + 4 个恢复/启动入口 + HTTP + 指标把 12 个依赖对象串起来（`tools/bustub-replica/main.cpp:210-300`）；`replicationd` 另有一套 12 个 setter 的顺序（`tools/replicationd/replicationd.cpp:333-433`）。两套顺序**不一致**。
3. 目前**已存在**一份 `bustub::replication::ReplicaConfig`（`src/include/replication/config.h:26-49`，replicationd 的 key=value 配置文件）以及 `ConfigCheck`/`ValidateConfig`/`FormatConfigCheck`/`ProbeWritableDirectory`（`src/include/replication/startup.h:29-43`）。Phase5 计划新建的 `replica_config.h` 会**与现有类型同名**，必须先定名/扩展现有类型。
4. 配置来源：`bustub-replica` **只有手写 CLI 解析**（无 argparse、无配置文件、无环境变量）；`replicationd` 是"配置文件 + CLI 覆盖"。两边的默认值/字段集不同（例如 election/heartbeat 只有 replicationd 能配）。
5. 所有权是"栈对象 + 借用指针"混合：`ReplicaServer` 拥有 `RaftNode`/`WalWriter`/`StateMachineHost`/`SnapshotService`/socket/线程；`wal_storage_`/`snapshot_file_`/`hard_state_`/`snapshot_store_`/`metrics_`/`transport` **全是借来的裸指针**，`RaftDeps` 15 个钩子逐项借用（`src/include/replication/raft_node.h:55-113`）。
6. `main.cpp` 的 6 处启动失败早退**全部**走 `shutdown_and_fail`（`:227-233`，调用点 `:254/:263/:269/:274/:281/:297`）；但 `replicationd` 的 9 处早退（`:362/:377/:384/:398/:405/:410/:427/:447/:454`）**都不调 Shutdown**，依赖 `ReplicaServer` 析构兜底，而其依赖对象声明在 server 之后（`:340-345`）→ 析构顺序先删依赖，存在 R-TH-07 型 UAF 窗口。
7. `main.cpp` 中 `metrics`（`:212`）声明在 `server`（`:210`）之后 → 析构先于 server，**违反 C15-9"registry 生命周期包住 server"**；`replicationd` 的 `metrics`（`:322`）在 server（`:333`）之前 → 满足。Phase5 `ReplicaApp` 应把 registry 收进 app 并保证顺序。
8. 测试侧没有共享 harness：至少 18 个文件用 `ReplicaServer probe{0, port}` 试端口（构造后只 `Start()`，靠析构 Shutdown）；正式用例至少 6 种装配范式；**Start() 之后调 setter 至少 3 个测试文件 / 10 个调用点**（`chunked_snapshot_test.cpp:481/525/527`、`cluster_faults_test.cpp:102`、`s4_lifecycle_regression_test.cpp:338/378/608-611`），另有 2 处生产顺序（`main.cpp:300`、`replicationd.cpp:433`）；`SetMetrics` 在 Start 前/后两种顺序都有生产/测试先例。
9. 另有 8 个 `test/recovery` 文件 + `tools/replication-demo` 用的是**遗留类 `ReplicatedWal`**（同名 setter：`SetWalFile`/`SetSnapshotFile`/`SetElectionTimeoutMs`/`SetHeartbeatMs`/`SetRaftTransport`/`SetTimeoutMs`），盘点 setter 归属时极易混淆，Phase5 的 Builder 不能把它们算进 `ReplicaServer` 的配置面。
10. Phase4 残留（T09/T14）**未执行**，且 doc20 §6 明确把 R-T09-01/02/03 标为"Phase 5 前置/Phase 5 修"、R-T14-01 标为"Phase 5 评估"：`R-SNAP-10`、`R-INV-06`、`R-INV-09`、`R-INV-11..15` 在当前代码里都能一行定位到未修点（详见 §8）。Phase5 若以"配置/Build 重构"为范围，必须把"不修算法缺陷、只做结构"的豁免写清，否则验收不能声称 lease/ReadIndex/快照标号安全。

---

## 1. ReplicaServer 全部 public setter 列表

### 1.1 口径

- 扫描命令：`grep -n "void Set[A-Z]" src/include/replication/tcp_transport.h`，命中 20 个**公有** Set\*；另有 1 个 `SetPeerFaults`（`h:419`）是 RPC 处理器（`PeerFaultsRequest`），不是配置 setter，单列在 §1.3。
- 同一头文件后半段 `TcpTransport` 也有 `SetAuthToken`（`h:582`）/`SetPeerAddress`（`h:597`）/`SetNetworkFaults`（`h:600`），**不属于 `ReplicaServer`**，Phase5 配置面盘点时需区分（出站认证要对两边都设置，见 `main.cpp:236-241`）。
- "Start 后"列语义：**允许** = 不拒绝、不 assert；**告警** = 会打 `setter_after_start` 事件（`tcp_transport.cpp:1299-1313`）；**安全** = 运行期调用不会造成对象/线程生命周期错乱。

### 1.2 Setter 全表（20 个）

| # | 签名 | 声明 | 实现 | 内部字段 / 转发目标 | Start 后 | 可空 / 边界 | 主要调用方（ReplicaServer 接收者） |
|---|---|---|---|---|---|---|---|
| 1 | `void SetMaxConnections(std::size_t)` | `h:234` | 头文件内联 | `max_connections_`（`h:512`，默认 128） | 允许、无告警；下一次 accept 生效，**安全** | 值语义；`0` = 所有连接被 `kBusy` 拒绝（`cpp:1703-1710`） | `test/recovery/replication_protocol_test.cpp:449` |
| 2 | `void SetWalStorage(WalStorage *)` | `h:248` | `cpp:1327-1338` | `wal_storage_`（`h:447`）+ **重建** `wal_writer_`（`h:450`，`make_unique<WalWriter>` `cpp:1330-1333`）+ 同步 `RaftDeps::wal_storage/wal_writer`（`cpp:1336-1337`） | 告警；**语义不安全**：`wal_writer_.reset()` 会停掉旧 writer（`wal_writer.cpp:30` dtor→Stop），新 writer 未 `Start()`，只有再调 `RecoverFromWal` 才启动（`raft_node.cpp:381`） | 可空：`nullptr` = 不持久化（注释 `h:247`） | `test/recovery/{chunked_snapshot,cluster_faults,fault_injection,snapshot_state,wal_log}_test`、`tools/bustub-replica/main.cpp:259`、`tools/replicationd/replicationd.cpp:395` |
| 3 | `void SetWalFile(WalFile *)` | `h:250` | `cpp:1340` | 直接转 `SetWalStorage(wal_file)`（`WalFile : public WalStorage`，`wal_file.h:40`）；告警事件名是 `SetWalStorage` | 同 #2 | 可空（同 #2） | `test/recovery/{append_batch,compaction,durability,partition,snapshot,symmetric_raft}_test` |
| 4 | `void SetSnapshotFile(SnapshotFile *)` | `h:261-265` | 头文件内联 | `snapshot_file_`（`h:448`）+ `RaftDeps::snapshot_file` | 允许、无告警；只影响之后 v1 安装/恢复路径，**安全** | 可空 | `test/recovery/snapshot_test.cpp:87,136`、`wal_log_test.cpp:377,403`、`compaction_test.cpp:232`、`tools/replicationd/replicationd.cpp:391`；`bustub-replica` 不设置 |
| 5 | `void SetSqlHandler(SqlHandler)` | `h:271` | 头文件内联 | `sql_handler_`（`h:456`，`std::function`） | 允许、无告警；但 `HandleSql` **无锁读取**（`cpp:1384`），运行期替换与 worker 线程存在数据竞争 | 可空：空 function → `HandleSql` 返回 `not_leader` + `"sql handler not configured"`（`cpp:1384-1388`） | `test/replica/s4_lifecycle_regression_test.cpp:557`、`tools/bustub-replica/main.cpp:243` |
| 6 | `void SetStateMachine(StateMachine *)` | `h:273` | `cpp:1359-1368` | **重建** `state_machine_host_`（`h:453`，`make_unique<StateMachineHost>`）+ `snapshot_service_->SetHost` + `RaftDeps::state_machine_host` | 告警；**语义不安全**（旧 host 可能正被 Apply 线程使用，指针被并发替换） | 可传 `nullptr`：仍创建 host，`HasStateMachine()==false` → 不 Apply（`state_machine_host.h:23-26`） | `test/recovery/{chunked_snapshot,cluster_faults,fault_injection,metrics,multi_node,snapshot_state}_test`、`test/replica/{raft_p0_regression,s4_lifecycle}_test`、两个工具 main |
| 7 | `void SetSnapshotStore(SnapshotStore *)` | `h:275` | `cpp:1348-1357` | `snapshot_store_`（`h:457`）+ `snapshot_service_->SetStore` + `RaftDeps::snapshot_store` | 告警；运行期改只影响之后快照，**基本安全** | 可空（`s4_lifecycle_regression_test.cpp:610` 显式传 `nullptr`） | 同上（除 metrics/multi_node 外）+ 两个工具 |
| 8 | `void SetSnapshotChunkBudget(int)` | `h:297` | 头文件内联 | `snapshot_service_->SetChunkBudget`（`snapshot_service.cpp:21`，`<1` 夹到 1；默认 8，`snapshot_service.h:135`） | 允许、无告警；这是**运行期调优参数**，`chunked_snapshot_test.cpp:525` 在 Start 后调 `1` | 值语义 | `test/recovery/chunked_snapshot_test.cpp:525` |
| 9 | `void SetHardState(HardState *)` | `h:305-309` | 头文件内联 | `hard_state_`（`h:449`）+ `RaftDeps::hard_state` | 允许、无告警；只影响之后落盘/加载，**安全** | 可空：`PersistHardStateLocked` 在 null 时直接通过（`raft_node.cpp:219-232`）、`LoadHardState` null 时通过（`raft_node.cpp:235-241`） | `test/recovery/durability_test.cpp`（5 处）、`symmetric_raft_test.cpp`（2 处）、`tools/bustub-replica/main.cpp:271`、`tools/replicationd/replicationd.cpp:407` |
| 10 | `void SetClusterPorts(std::vector<int>)` | `h:342` | `cpp:1526-1529` | `RaftNode::SetClusterPorts`（`raft_node.cpp:132-141`）→ `cluster_ports_`（`raft_node.h:550`）；**重置 per-peer next/match/last_ack、失效 lease、重置选举 deadline** | 告警；运行期改会**清掉复制进度** | 可传空：空表 = 不选举（`raft_node.cpp:840` 直接 `return false`）；单节点也必须传 `{自己端口}`（测试均如此，如 `s4_lifecycle_regression_test.cpp:306`） | 13 个文件：`test/recovery/{append_batch,auth,chunked_snapshot,cluster_faults,fault_rpc,metrics,multi_node,prevote,symmetric_raft}_test`、`test/replica/{raft_p0_regression,s4_lifecycle}_test`、两个工具 main（`main.cpp:277`、`replicationd.cpp:415`） |
| 11 | `void SetTransport(RaftTransport *)` | `h:344` | `cpp:1531-1538` | `RaftNode::SetTransportLocked`（`transport_`，`raft_node.h:552`）+ `snapshot_service_->SetTransport` | 告警；**既有用例依赖 Start 后装配**（`chunked_snapshot_test.cpp:481/527`、`cluster_faults_test.cpp:102`） | 可空：null 时 `StartElection`/`ReplicateOnce`/ReadIndex 直接返回（`raft_node.cpp:840/1049/1288`）、快照发送返回 false（`snapshot_service.cpp:109`） | 11 个文件（装箱方式见 §6）；两个工具 main（`main.cpp:278` 装的是 `FaultyRaftTransport`、`replicationd.cpp:416` 装 `TcpTransport`） |
| 12 | `void SetAuthToken(std::string)` | `h:347` | `cpp:1540-1544` | `auth_token_`（`h:531`，在 `raft_node_.Latch()` 内写） | 告警；新连接按新 token 校验（`cpp:1730-1743` 每连接开头读），旧连接不受影响 | 可空：空 = 关闭认证 | `test/recovery/auth_test.cpp:54`、`tools/bustub-replica/main.cpp:240`、`tools/replicationd/replicationd.cpp:335`；**出站还需** `TcpTransport::SetAuthToken`（`main.cpp:237`、`replicationd.cpp:325`） |
| 13 | `void SetFaultInjectionEnabled(bool)` | `h:350` | 头文件内联 | `fault_injection_enabled_`（`h:532`） | 允许、无告警，**安全** | 值语义；仅控制远程 `SetPeerFaults`（`cpp:1621-1623`） | `test/recovery/fault_rpc_test.cpp:70`、`tools/replicationd/replicationd.cpp:336` |
| 14 | `void SetLeaseReadEnabled(bool)` | `h:353` | `cpp:1547-1550` | `RaftNode::SetLeaseReadEnabled`（`raft_node.cpp:153-159`）→ `lease_read_enabled_`（`raft_node.h:571`），关闭时失效 lease | 告警；**无参数校验**（R-INV-14） | 值语义 | `test/recovery/multi_node_test.cpp:91`、`test/replica/raft_p0_regression_test.cpp`（3 处）、`replicationd.cpp:337` |
| 15 | `void SetLeaseDurationMs(int)` | `h:354` | `cpp:1552-1555` | `raft_node.cpp:161-164` → `lease_duration_ms_`（`h:572`，`std::max(1, ms)`） | 告警；无校验（R-INV-14） | 值语义，`<=0` 夹到 1 | `multi_node_test.cpp:92`、`raft_p0_regression_test.cpp`（2 处）、`replicationd.cpp:338` |
| 16 | `void SetMaxClockDriftMs(int)` | `h:355` | `cpp:1557-1560` | `raft_node.cpp:166-169` → `max_clock_drift_ms_`（`h:573`，`std::max(0, ms)`） | 告警；**该字段全仓无读取点 = 死配置**（`grep max_clock_drift_ms_` 仅 `raft_node.cpp:168` 写 + `raft_node.h:573` 声明） | 值语义 | `multi_node_test.cpp:93`、`raft_p0_regression_test.cpp`（2 处）、`replicationd.cpp:339` |
| 17 | `void SetBindAddress(std::string)` | `h:365` | 头文件内联 | `bind_address_`（`h:437`，默认 `"127.0.0.1"`）；在 `Start()` 里解析（`cpp:1223-1228`）：`"0.0.0.0"` 或空 → `INADDR_ANY` | 允许、无告警，但 **静默无效**（bind 已发生） | 空串 = 绑任意地址 | **仅** `tools/replicationd/replicationd.cpp:334`；`bustub-replica` 从不设置（固定回环） |
| 18 | `void SetMetrics(MetricsRegistry *)` | `h:378` | `cpp:1429-1517` | `metrics_`（`h:535`）+ 注册全部 gauge/counter/histogram；`nullptr` 早退（`cpp:1431-1433`） | 允许、无告警；契约要求 Start/StartRaft 之后（C15-7/C15-8，`h:162-164`），HTTP 先起再注册（见 `s4_lifecycle_regression_test.cpp:314-316`） | 可空（nullptr = 不注册）；**无注销接口**（R-TH-08），registry 必须比 server 活得久 | `metrics_test.cpp:151`（Start **前**）、`wal_log_test.cpp:420`（Start 前）、`s4_lifecycle_regression_test.cpp:338,378`（Start 后）、`main.cpp:300`、`replicationd.cpp:433` |
| 19 | `void SetHeartbeatMs(int)` | `h:381` | 头文件内联 → `raft_node.cpp:143-146` | `heartbeat_ms_`（`raft_node.h:579`，默认 50，C15-10） | 允许、无告警；下一轮 RaftLoop 生效，**基本安全** | 值语义，无范围校验 | 8 个 `test/recovery` 文件 + `test/replica/{raft_p0_regression,s4_lifecycle}_test`、`replicationd.cpp:422`；**`bustub-replica` 不设置（用默认 50）** |
| 20 | `void SetElectionTimeoutMs(int)` | `h:382` | 头文件内联 → `raft_node.cpp:148-151` | `election_timeout_ms_`（`raft_node.h:580`，默认 300，C15-10） | 允许、无告警；不重算已定的 `election_deadline_`（下次 Reset 才生效） | 值语义，无范围校验 | 8 个 `test/recovery` 文件 + `test/replica/{raft_p0_regression,s4_lifecycle}_test`、`replicationd.cpp:419`；**`bustub-replica` 不设置（默认 300）** |

### 1.3 非 setter 但同样决定装配结果的公有入口

| 入口 | 签名位置 | 说明 |
|---|---|---|
| 构造 | `h:196`；`cpp:1127-1182` | `ReplicaServer(int id, int port)`：注入 node id、把 `stopping_` 借给 RaftNode、创建 `SnapshotService` 并装 13 个回调、同步 15 个 deps 钩子 |
| `RecoverFromWal` | `h:252`；`cpp:1322`（转发 `raft_node_.RecoverFromWal`） | **会启动 `WalWriter` 组提交线程**（`raft_node.cpp:381`）；必须在 `Start()` 前 |
| `LoadHardState` | `h:310`；`cpp:1325` | 装配期入口 |
| `Start` / `Stop` / `StartRaft` / `StopRaft` / `Shutdown` | `h:211/219/375/389/400`；`cpp:1190/1244/1566/1568/1570` | 生命周期状态机（`h:143-158`、`h:481-490`） |
| `SetPeerFaults` | `h:419`（非配置 setter） | RPC 处理器，受 `fault_injection_enabled_` 门控（`cpp:1621-1623`） |

### 1.4 运行期 setter 语义分级（Phase5 收紧的输入）

| 级别 | setter | 依据 |
|---|---|---|
| 运行期安全（调优参数） | `SetMaxConnections`、`SetSnapshotChunkBudget`、`SetFaultInjectionEnabled`、`SetHeartbeatMs`、`SetElectionTimeoutMs` | 原子/普通字段或 Raft 字段，下次循环生效（`cpp:1703`、`snapshot_service.cpp:21`、`raft_node.cpp:143-151`） |
| 运行期"写进去但基本不生效" | `SetBindAddress`（bind 已完成）、`SetSnapshotFile`/`SetHardState`（只影响之后的落盘路径） | `cpp:1223-1228`、`cpp:261-265`、`cpp:305-309` |
| 运行期告警 + 语义不安全 | `SetWalStorage`/`SetWalFile`（替换 writer）、`SetStateMachine`（重建 host）、`SetSnapshotStore`、`SetClusterPorts`（清进度）、`SetTransport`、`SetAuthToken`、`SetLease*` | `tcp_transport.cpp:1299-1313`；重建/重置点见 §1.2 |
| 无锁读取风险 | `SetSqlHandler`（`HandleSql` 无锁读 `cpp:1384`）、`SetMetrics`（registry 无注销，`cpp:1429+`） | 代码行 |
| 完全冻结语义（文档承诺） | C15-8 要求"装配 Set\* 在 Start 前完成"，但实现只告警（`h:166-170`、`cpp:1299-1313`） | 文档 vs 实现 |

---

## 2. main.cpp 当前装配顺序（逐行/阶段）

文件：`tools/bustub-replica/main.cpp`（430 行）。按时间分 14 个阶段：

| 阶段 | 行号 | 内容 | 备注 |
|---|---|---|---|
| A 参数解析 | `135-165` | `Options` 默认值；`GetIntArg`/`GetArg` 逐 flag 读取；`--interactive`/`--serve` 扫描 | 无 argparse、无 `--help`、未知参数**静默忽略** |
| B 必填校验 | `167-181` | `--port<=0` → `return 2`；`--id` 越界 → `return 2`；`ports[id]==0` 用 `--port` 补 | 两处早退都在 server 构造**之前** |
| C 路径推导 | `183-200` | 默认根 `artifacts/sql-replica/node<id>/`，推 `db`/`raft`/`snap`/`hard_state.bin`，`create_directories` | 硬编码路径前缀 |
| D 日志/PID | `202-208` | `Logger::Configure(false, id, kInfo)`；可选 `--pid-file` 写入 | 无环境变量 |
| E 核心对象构造 | `210-219` | `ReplicaServer server{id, port}`（210）；`SqlCommandStateMachine`（211）；`MetricsRegistry`（212）；`ServerSqlConsensus` 适配器（213）；`SqlReplicaService`（214）；`sql_service.RegisterMetrics`（215）；2 个 SQL gauge（216-219） | `http_server` 仅声明（220） |
| F 停机兜底 lambda | `227-233` | `shutdown_and_fail`：先 `http_server->Stop()`（若已建）再 `server.Shutdown()`，`return 1` | 全部启动失败路径共用 |
| G 传输 + 认证 | `234-241` | `TcpTransport transport{ports}`（234）；`FaultyRaftTransport faulty_transport{&transport, ports.size()}`（235）；`transport.SetAuthToken`（236-238）；`server.SetAuthToken`（239-241） | 出站/入站 token 分两处 |
| H 状态机 + SQL | `242-245` | `server.SetStateMachine(state_machine.get())`（242）；`server.SetSqlHandler([&](...)->SqlReply{...})`（243-245） | handler 捕获 `sql_service` |
| I WAL + 快照 | `247-259` | `WalLog wal_log{raft_dir}`（247）；可选 `SetArchiveDir`（248-250）；`wal_log.Open(&error)`（252-255，失败走 shutdown_and_fail）；`SnapshotStore snapshot_store{snapshot_dir}`（256）；`CleanupBroken()`（257）；`server.SetSnapshotStore(&snapshot_store)`（258）；`server.SetWalStorage(&wal_log)`（259） | 先状态机/快照再 WAL，与 `replicationd.cpp:348` 注释一致 |
| J 恢复 | `261-275` | `server.RecoverFromWal(&error)`（261-264，失败兜底）；`HardState hard_state{hard_state_path}`（266）；`hard_state.Load`（267-270）；`server.SetHardState(&hard_state)`（271）；`server.LoadHardState(&error)`（272-275） | `LoadHardState` 在 `RecoverFromWal` 之后 |
| K 集群装配 | `277-278` | `server.SetClusterPorts(options.ports)`；`server.SetTransport(&faulty_transport)` | 用故障注入装饰器，默认不注入（`faulty_raft_transport.h:26-28`，faults 表为空） |
| L 启动 | `279-283` | `server.Start()`（失败兜底）；`server.StartRaft()` | `StartRaft` 无返回值/无错误上抛 |
| M HTTP 指标 | `284-299` | 若 `--metrics-port>0`：建 `HttpServer`、挂 `/metrics` `/healthz` `/readyz`、`Start(&http_error)`（失败兜底） | HTTP 先起 |
| N 指标注册 | `300` | `server.SetMetrics(&metrics)` | **在 Start/StartRaft/HTTP 之后**，与 `s4_lifecycle_regression_test.cpp:314-316` 注明的"生产顺序"一致 |
| O 后台事务清理线程 | `302-328` | `std::thread txn_monitor`：切主时对遗留 txn 发 Abort（100ms 轮询） | 唯一自建后台线程 |
| P 主循环 | `330-419` | `wait_leader`（`--wait-ms`，默认 15000，50ms 轮询）；`run_write`/`run_read`/`run_statement`；`--sql` 一次性或 stdin 交互；`--serve` 空转 | |
| Q 停机 | `421-429` | `txn_monitor_stop` + join（421-424）→ `http_server->Stop()`（425-427）→ `server.Shutdown()`（428）→ `return exit_code` | 顺序 = 外部写线程 → HTTP → server（符合 C15-6） |

### 2.1 与"推荐装配顺序"的差异（文档 `tcp_transport.h:166-170`）

推荐：`装配 Set* → RecoverFromWal → LoadHardState → SetClusterPorts/SetTransport/超时参数 → Start() → StartRaft() → SetMetrics() → HTTP::Start()`。

| 差异 | 事实 | 影响 |
|---|---|---|
| D1 | `main.cpp` 实际是 **HTTP::Start() → SetMetrics()**（`:284-300`），与推荐文字相反，但与 `s4_lifecycle_regression_test.cpp:314-316` 和 B1/ABBA 修复意图一致 | Phase5 必须**二选一并写死**，否则 Builder 无唯一顺序 |
| D2 | `SetAuthToken`/`SetStateMachine`/`SetSqlHandler` 在 WAL 打开之前（`:236-245`） | 顺序上无依赖，Builder 可固化 |
| D3 | `SetHardState` 在 `RecoverFromWal` **之后**（`:271` vs `:261`） | `RecoverFromWal` 不用 hard state，安全；但 Builder 需要表达"哪些 setter 必须在恢复前" |
| D4 | `bustub-replica` 从不设置：`SetBindAddress`、`SetFaultInjectionEnabled`、`SetLease*`、`SetHeartbeatMs`、`SetElectionTimeoutMs`、`SetMaxConnections`、`SetSnapshotChunkBudget`、`SetSnapshotFile`、`SetWalFile` | 这 9 个配置在 SQL 侧**无法通过 CLI 配**，只能用默认值；Phase5 `ReplicaConfig` 需要决定是否补齐 |
| D5 | `MetricsRegistry` 声明在 `server` 之后（`:212` vs `:210`）→ 析构先于 server | 违反 C15-9；Phase5 `ReplicaApp` 应持有 registry 且放在 server 之前（对比 `replicationd.cpp:322` vs `:333` 的正确顺序） |

---

## 3. 配置字段来源（CLI / env / 硬编码）与默认值

### 3.1 `bustub-replica` 的 CLI 面（`tools/bustub-replica/main.cpp`）

解析器是手写 `GetArg`/`GetIntArg`（`:70-86`）+ `ParsePorts`（`:88-98`），**无 argparse 库、无 `--help`、未知参数静默忽略、同名 flag 只取第一个**。

| flag | 类型 | 默认值 | 读取行 | 去向 |
|---|---|---|---|---|
| `--id` | int | `0` | `:136` | `ReplicaServer(id, port)`、日志节点号、SQL `self_node` |
| `--port` | int | `0`（必填，`<=0` 直接 `return 2`） | `:137`、校验 `:167-170` | server 监听端口 |
| `--wait-ms` | int | `15000` | `:138` | 等 leader 上限（`:331`） |
| `--metrics-port` | int | `0`（0 = 不开 HTTP） | `:139` | `HttpServer` 端口（`:284-285`） |
| `--peers` | string | 空 → `{port}` | `:140-141`、`:171-174` | `SetClusterPorts`、`TcpTransport` 构造（`:234/:277`） |
| `--db` | string | `artifacts/sql-replica/node<id>/bustub.db` | `:142-143`、`:185-187` | `SqlCommandStateMachine`（`:211`） |
| `--raft-data` | string | `artifacts/sql-replica/node<id>/raft` | `:144-145`、`:188-190` | `WalLog` 目录（`:247`） |
| `--snapshot-dir` | string | `artifacts/sql-replica/node<id>/snap` | `:146-147`、`:191-193` | `SnapshotStore`（`:256`） |
| `--hard-state` | string | `artifacts/sql-replica/node<id>/hard_state.bin` | `:148-149`、`:194-196` | `HardState`（`:266`） |
| `--sql` | string | 空（空则交互/serve） | `:150-151` | 一次性执行（`:399-413`） |
| `--auth-token` | string | 空 = 关认证 | `:152-153` | 两边 `SetAuthToken`（`:237/:240`） |
| `--pid-file` | string | 空 = 不写 | `:154-156`、`:203-208` | 诊断 |
| `--archive-dir` | string | 空 | `:155`、`:157`、`:248-250` | `wal_log.SetArchiveDir` |
| `--interactive` | flag | false | `:158-161` | 交互态 |
| `--serve` | flag | false | `:162-164`、`:415-419` | 常驻不退出 |

### 3.2 硬编码常量（`bustub-replica` 无 CLI 的配置）

| 项 | 值 | 位置 |
|---|---|---|
| 默认数据根目录 | `cwd/artifacts/sql-replica/node<id>` | `main.cpp:183-184` |
| 日志初始化 | `json=false`、`min_level=kInfo` | `main.cpp:202`（`Logger::Configure`，`log.h:38`） |
| 事务清理轮询 | 100 ms | `main.cpp:326` |
| 等 leader 轮询 | 50 ms | `main.cpp:336` |
| 选举/心跳 | 300 / 50 ms（**不设，用默认**） | `raft_node.h:579-580`；`main.cpp` 无调用 |
| lease 三参数 | false / 150 / 20（不设，用默认） | `raft_node.h:571-573` |
| 连接上限 | 128 | `tcp_transport.h:512` |
| bind 地址 | `127.0.0.1` | `tcp_transport.h:437` |
| 快照块预算 | 8（每轮 8×64KiB） | `snapshot_service.h:135`、`snapshot_service.cpp:18` |
| 快照发送节流 | 500 ms / peer | `snapshot_service.cpp:134` |
| socket / connect / vote / AE / accept 超时 | 3000 / 500 / 200 / 500 / 20 ms | `tcp_transport.cpp:133,136,157,160,245` |
| Propose deadline / ReadIndex 等待 | 10 s / 2 s | `raft_node.cpp:1198`、`raft_node.cpp:1351` |
| RaftLoop 轮询 | 10 ms | `raft_node.cpp:794` |
| 协议版本 | `kReplicationVersion="0.4.0"`、`kProtocolVersion=4` | `version.h:18,25` |

### 3.3 环境变量

**无。** `bustub-replica` 与 `replicationd` 都不读环境变量（全仓 `getenv` 只出现在与复制层无关的位置：`src/execution/mock_scan_executor.cpp:25-38`、`src/common/trace.cpp:45,52`、`tools/raft-cluster-demo/raft-cluster-demo.cpp:167`、`test/txn/concurrency_experiment_test.cpp:48`）。Phase5 若要支持 env 覆盖，属于**新增能力**，不是"收编现有来源"。

### 3.4 `replicationd` 的另一套配置面（Phase5 必须统一的对象）

- 配置文件 `key = value`（`#` 注释）：`bustub::replication::ReplicaConfig`，字段与默认值见 `src/include/replication/config.h:26-49`；解析器 `config.cpp:57-120`，未知 key **直接报错**（`config.cpp:114-117`）。
- CLI 覆盖：`replicationd.cpp:118-189`（`--id/--port/--idle-ms/--wal/--data-dir/--segment-bytes/--hard-state/--snapshot/--snapshot-dir/--state-machine/--snapshot-interval-ms/--peers/--bind/--metrics-port/--metrics-bind/--auth-token/--allow-fault-rpc/--lease-read/--lease-duration-ms/--max-clock-drift-ms/--import-v1-snapshot/--log-json/--log-level/--check-config/--version/--help`）。
- 启动校验：`ValidateConfig`（`startup.cpp:75-148`）+ `--check-config`（`replicationd.cpp:175-176,312-316`）。
- 默认值差异：`lease_duration_ms=150`、`max_clock_drift_ms=20`、`bind=127.0.0.1`、`metrics_bind=127.0.0.1`（`replicationd.cpp:106-112`）；`ReplicaConfig` 里另有 `election_timeout_ms=300`、`heartbeat_ms=50`、`wal_segment_bytes=64MiB`、`state_machine="log"`（`config.h:34-45`）。
- **命名冲突**：visit doc10 计划新建 `src/include/replication/replica_config.h`，但 `bustub::replication::ReplicaConfig` 已被 replicationd 占用（`config.h:26`），且被 `metrics_test.cpp:114,129`、`startup_test.cpp:30` 直接使用。Phase5 只能在"扩展 `config.h` 的 ReplicaConfig"和"新建不同名类型（如 `ReplicaAppConfig`）"之间二选一。

---

## 4. 依赖对象所有权 / 生命周期

### 4.1 `ReplicaServer` 内部的拥有关系

| 成员 | 类型/声明 | 谁创建 | 谁销毁 / 关键动作 |
|---|---|---|---|
| `raft_node_` | 值成员 `h:445` | 构造函数（`cpp:1127`） | 随 server 析构；其 `raft_thread_`（`raft_node.h:560`）由 `Shutdown→StopRaft` join（`raft_node.cpp:771-787`），join 前若析构则 `std::terminate` |
| `wal_writer_` | `unique_ptr<WalWriter>` `h:450` | `SetWalStorage`（`cpp:1330-1333`） | 替换或析构时 `~WalWriter→Stop()`（`wal_writer.cpp:30`） |
| `state_machine_host_` | `unique_ptr` `h:453` | `SetStateMachine`（`cpp:1362`） | 每次调用重建 → 旧 host 立即 delete |
| `snapshot_service_` | `unique_ptr` `h:454` | 构造函数（`cpp:1151-1161`） | 随 server 析构 |
| `listen_socket_` | `SocketHandle` `h:517` | `Start`（`cpp:1237`） | RAII `SocketHandle::Reset`（`cpp:1116-1121`）；`Stop` 里显式 `Reset`（`cpp:1268`） |
| `connections_` | `vector<SocketHandle>` `h:521` | accept 循环（`cpp:1712-1714`） | worker 摘除/`Stop` 兜底（`cpp:1288-1295`） |
| `workers_` | `vector<Worker>`（含 `std::thread`）`h:524-528` | accept 循环（`cpp:1725-1730`） | `Stop` 逐个 join 后 clear（`cpp:1281-1286`） |
| `thread_` | accept 线程 `h:507` | `Start`（`cpp:1239`） | `Stop` join（`cpp:1265-1267`） |
| `sql_handler_` | `std::function` `h:456` | `SetSqlHandler` | 捕获引用的生命周期由调用方保证（`main.cpp:243-245` 捕获 `sql_service`/`state_machine`） |
| 计数器/Histogram | `h:459-465`、`h:537` | 由 server 拥有，地址交给 metrics/快照注册 | 随 server 析构；`MetricsRegistry` 里的 lambda 若在 server 之后被 Render 就是 UAF（R-TH-08/C15-9） |

### 4.2 借来的依赖（`ReplicaServer` / `RaftNode` 不拥有）

| 借用对象 | 借用方字段 | 装配 setter | 生命周期要求 |
|---|---|---|---|
| `WalStorage *` | `ReplicaServer::wal_storage_` `h:447`；`RaftDeps::wal_storage` `raft_node.h:57` | `SetWalStorage`/`SetWalFile` | 必须比 server 的全部线程活得久（R-TH-07） |
| `SnapshotFile *` | `h:448`；`RaftDeps::snapshot_file` `h:74` | `SetSnapshotFile` | 同上 |
| `HardState *` | `h:449`；`RaftDeps::hard_state` `h:59` | `SetHardState` | 同上 |
| `SnapshotStore *` | `h:457`；`RaftDeps::snapshot_store` `h:76` | `SetSnapshotStore` | 同上 |
| `MetricsRegistry *` | `h:535` | `SetMetrics` | registry 必须比 server 活得久（C15-9）——`main.cpp` 当前**不满足** |
| `RaftTransport *` | `RaftDeps`（`raft_node.h:552`，经 `SetTransportLocked`） | `SetTransport` | 必须比 raft 线程活得久 |
| `StateMachine *` | 由 `state_machine_host_` 间接借用（`state_machine_host.h:40`） | `SetStateMachine` | 同上 |

`RaftDeps` 共 **15 个钩子**（`raft_node.h:55-113`，doc20 §1.1 亦记为 15 个）：`wal_storage`、`hard_state`、`state_machine_host`、`wal_writer`、`snapshot_file`、`snapshot_store`、`snapshot_service`、`install_snapshots_total`、`stopping`、`snapshot_send_latency`、`fill_append_entries`、`lifecycle_latch`、`is_server_thread`、`mark_server_thread`、`raft_start_allowed`。全部允许 `nullptr`（"未装配即跳过"，`raft_node.h:53`），这既是默认构造单测能工作的原因，也是 Phase5 无法靠类型系统发现漏装配的原因。

### 4.3 `main.cpp` 的对象图与析构顺序（关键风险）

声明顺序（自上而下）与**逆序**析构：

| 声明序 | 对象 | 行 | 析构序 | 备注 |
|---|---|---|---|---|
| 1 | `ReplicaServer server` | 210 | **最后** | 其 dtor 会再调 `Shutdown()`（`cpp:1184-1188`），但此时依赖已死 |
| 2 | `unique_ptr<SqlCommandStateMachine>` | 211 | 10 | 被 server 的 sql_handler/状态机借用 |
| 3 | `MetricsRegistry metrics` | 212 | 9 | **先于 server 析构（违反 C15-9）** |
| 4 | `ServerSqlConsensus consensus_port` | 213 | 8 | 非拥有，借用 server |
| 5 | `SqlReplicaService sql_service` | 214 | 7 | 非拥有，借用 state_machine + consensus |
| 6 | `unique_ptr<HttpServer>` | 220 | 6 | dtor→Stop（`http_server.cpp:100`） |
| 7 | `TcpTransport transport` | 234 | 5 | 被 server（经 faulty）借用 |
| 8 | `FaultyRaftTransport faulty_transport` | 235 | 4 | 借用 transport |
| 9 | `WalLog wal_log` | 247 | 3 | 被 server 的 WalWriter 借用 |
| 10 | `SnapshotStore snapshot_store` | 256 | 2 | 被 server/SnapshotService 借用 |
| 11 | `HardState hard_state` | 266 | 1 | 被 RaftNode 借用 |

结论：**server 最后析构，依赖先死**——正常路径靠 `Shutdown()`（`:428`）与失败路径 `shutdown_and_fail`（`:231`）把线程在依赖还活着时收干净；一旦有路径漏调 Shutdown，server dtor 会在依赖已释放后才 `StopRaft/Stop/WalWriter::Stop`，构成 UAF（正是 R-TH-07 描述的问题，doc17 §6.7 `:242`）。

### 4.4 线程清单与停机顺序

| 线程 | 归属 | 创建/join | 停机顺序契约（C15-6，`tcp_transport.h:153-156`） |
|---|---|---|---|
| accept | `ReplicaServer::thread_` | `Start` `cpp:1239` / `Stop` `cpp:1265-1267` | 3rd |
| 每连接 worker | `ReplicaServer::workers_` | accept 循环 / `Stop` `cpp:1281-1285` | 3rd |
| Raft 定时器 | `RaftNode::raft_thread_` | `StartRaft` `raft_node.cpp:768` / `StopRaft` `:784-786` | 2nd（`Shutdown` 先 `StopRaft` `cpp:1586`） |
| WalWriter 组提交 | `WalWriter::thread_` | `RecoverFromWal` 启动（`raft_node.cpp:381`）/ `WalWriter::Stop` | 4th（`cpp:1588-1590`） |
| HTTP | `HttpServer::thread_` | `HttpServer::Start` / `Stop`（`http_server.cpp:144-153`） | 1st（外部写线程之后、server 之前） |
| txn_monitor | `main.cpp:303` 局部 `std::thread` | main 创建 / `:421-424` join | 0th（最外层写线程） |
| snapshot 线程（仅 replicationd） | `replicationd.cpp:473` | 工具自建 / `stop_snapshot()` `:489-494` | 0th |

`ReplicaServer::Shutdown` 实际顺序（`cpp:1570-1592`）：`stopping_ := true`（1585）→ `StopRaft()`（1586）→ `Stop()`（1587）→ `wal_writer_->Stop()`（1588-1590）→ `shutdown_done_`（1591）。`Stop` 内部（`cpp:1244-1297`）：`stopping_`（1252）→ 生命周期锁/幂等（1255-1261）→ join accept（1265-1267）→ 关 listen（1268）→ `ShutdownSocket` 唤醒 worker（1270-1280）→ join workers（1281-1285）→ 清连接（1288-1295）→ `kTerminated`（1296）。

两处顺序违例（Phase5 应修）：

1. `main.cpp` registry 先于 server 死（§4.3 第 3 行），与 C15-9"registry 生命周期包住 server"相反。
2. `replicationd` 的 `shutdown()`（`replicationd.cpp:498-509`）先 `server.Shutdown()`，HTTP 直到 main 返回后的析构才 `Stop()`（`http_server.cpp:100`），违反 C15-9"HTTP 必须先 Stop 再 Shutdown server"；而 `main.cpp:425-428` 是正确的。

---

## 5. 启动失败路径（哪些 early return 跳过 Shutdown）

### 5.1 `tools/bustub-replica/main.cpp`

| 行 | 阶段 | 是否 Shutdown | 退出码 | 说明 |
|---|---|---|---|---|
| `:169` | 端口未给 | —（server 尚未构造，`:210`） | 2 | 安全 |
| `:177` | `--id` 越界 | —（同上） | 2 | 安全 |
| `:254` | `wal_log.Open` 失败 | ✅ `shutdown_and_fail` | 1 | 保留错误串到 stderr |
| `:263` | `RecoverFromWal` 失败 | ✅ | 1 | WalWriter 可能已 Start（`raft_node.cpp:381`），Shutdown 会 Stop |
| `:269` | `hard_state.Load` 失败 | ✅ | 1 | |
| `:274` | `LoadHardState` 失败 | ✅ | 1 | |
| `:281` | `server.Start()` 失败（端口占用等） | ✅ | 1 | Start 已回到 `kStopped`（`cpp:1206-1209`） |
| `:297` | `http_server->Start` 失败 | ✅ | 1 | `http_server` 非空，先 `Stop` |
| `:429` | 正常结束 | ✅（`:428` 显式） | `exit_code` | 421-428 顺序：txn_monitor → HTTP → server |

结论：**server 构造之后没有任何一条 return 跳过 Shutdown**；缺口只有两个：
- `shutdown_and_fail` 一律返回 `1`（`main.cpp:232`），把"配置错误（本应 2）/运行错误（1）"抹平，Phase5 的 Build 阶段错误码需要重新设计；
- 靠人工纪律而没有 RAII scope guard：`shutdown_and_fail` 定义在 `:227`，如果未来在 `:210-227` 之间插入 return 就会漏（Phase5 `ReplicaApp` 应在 Build 成功即持有"必须 Shutdown"的所有权）。

### 5.2 `tools/replicationd/replicationd.cpp`（server 构造于 `:333`）

| 行 | 场景 | 是否 Shutdown/停 HTTP | 退出码 | 风险 |
|---|---|---|---|---|
| `:362` | `--state-machine` 非法 | ❌ | 2 | 此时只有简单 setter，无线程，风险低 |
| `:377` | `--data-dir` 的 `WalLog::Open` 失败 | ❌ | 1 | |
| `:384` | `--wal` 的 `WalFile::Open` 失败 | ❌ | 1 | |
| `:398` | `RecoverFromWal` 失败 | ❌ | 1 | WalWriter 可能已启动（`raft_node.cpp:381`）→ 依赖对象 `wal_storage`（`:341`）先析构 ≈ UAF 窗口 |
| `:405` | `HardState::Load` 失败 | ❌ | 1 | |
| `:410` | `LoadHardState` 失败 | ❌ | 1 | |
| `:427` | `server.Start()` 失败 | ❌ | 1 | **WalWriter 线程已在跑**（`:396` 恢复过），依赖 `wal_storage` 先死 → R-TH-07 型 UAF |
| `:447` | `http_server->Start` 失败 | ❌ | 1 | 同上，且 HTTP 未 Stop |
| `:454` | `--snapshot-interval-ms` 无 `--snapshot-dir` | ❌ | 2 | 实际不可达：`ValidateConfig` 已在 `:291-300` 用 `startup.cpp:93-95` 拒绝，属重复防御 |

结论：`replicationd` **没有** `main.cpp` 那样的统一兜底。它靠 `ReplicaServer` 析构里的 `Shutdown()` 兜底，但依赖 unique_ptr 声明在 server **之后**（`replicationd.cpp:340-345` vs `:333`），析构时依赖先释放 → 与 R-TH-07 同型的 UAF 窗口。这就是 `docs/整合/17_Phase4后续执行计划.md:242` 把它登记为"留 Phase 5 `ReplicaApp`"的原因。

### 5.3 `ReplicaServer::Start()` 内部失败点（返回 false 而非抛错）

| 行 | 失败点 | 处理 |
|---|---|---|
| `cpp:1213-1215` | `socket()` 失败 | `fail_start()`（`cpp:1206-1209`，回 `kStopped` 可重试） |
| `cpp:1225-1228` | `inet_pton` 解析 `bind_address_` 失败 | 关 fd + `fail_start` |
| `cpp:1229-1232` | `bind()` 失败（端口占用） | 关 fd + `fail_start` |
| `cpp:1233-1236` | `listen()` 失败 | 关 fd + `fail_start` |

`Start()` 只返回 bool，**不带错误串**（`h:211`），`main.cpp:280` 只能打印 "cannot bind port"。Phase5 "启动错误在 Build 阶段报出"（doc10 `:659`）需要新机制（`ConfigCheck` 可复用，见 §7）。

---

## 6. 测试 / 工具构造 ReplicaServer 的方式

### 6.1 构造点统计（`grep "ReplicaServer x{...}|make_unique<ReplicaServer>|new ReplicaServer"`）

| 文件 | 构造点 | 文件 | 构造点 |
|---|---|---|---|
| `test/recovery/replication_protocol_test.cpp` | 10 | `test/recovery/snapshot_state_test.cpp` | 5 |
| `test/replica/s4_lifecycle_regression_test.cpp` | 8 | `test/recovery/chunked_snapshot_test.cpp` | 5 |
| `test/replica/raft_p0_regression_test.cpp` | 7 | `test/recovery/snapshot_test.cpp` | 4 |
| `test/recovery/fault_injection_test.cpp` | 7 | `test/recovery/symmetric_raft_test.cpp` | 3 |
| `test/recovery/durability_test.cpp` | 7 | `test/recovery/{prevote,partition,fault_rpc,compaction,append_batch}_test.cpp` | 各 3 |
| `test/recovery/wal_log_test.cpp` | 6 | `test/recovery/{multi_node,metrics,election,cluster_faults,auth}_test.cpp` | 各 2 |
| `test/recovery/tcp_robustness_test.cpp` | 1 | `test/recovery/replication_concurrency_test.cpp` | 1 |
| `tools/replicationd/replicationd.cpp` | 1 | `tools/bustub-replica/main.cpp` | 1 |

### 6.2 六种装配范式（setter 序列）

| 范式 | 代表位置 | 序列 |
|---|---|---|
| P0 探针（只 Start，无 setter） | `multi_node_test.cpp:50`、`durability_test.cpp:52`、`s4_lifecycle_regression_test.cpp:74`、`tcp_robustness_test.cpp:68` 等 ≥18 个文件 | `ReplicaServer probe{0,port}` → `probe.Start()` → 析构（dtor Shutdown） |
| P1 单节点 follower（只测入站协议） | `durability_test.cpp:102-106`、`fault_injection_test.cpp:92-102`、`wal_log_test.cpp:402-405` | `SetWalStorage`/`SetWalFile` →（可选 `RecoverFromWal`）→ `Start()`；无 `SetClusterPorts`/`SetTransport` |
| P2 单节点全装配（选主 + 提交） | `s4_lifecycle_regression_test.cpp:303-311`、`metrics_test.cpp:144-153`、`auth_test.cpp:51-58`、`prevote_test.cpp:232-238` | `SetStateMachine` → `SetClusterPorts` → `SetTransport` → `SetElectionTimeoutMs` → `SetHeartbeatMs` →（`SetMetrics`，可在 Start 前）→ `Start` → `StartRaft` |
| P3 多节点集群（transport 后装） | `multi_node_test.cpp:83-102`、`s4_lifecycle_regression_test.cpp:215-242`、`chunked_snapshot_test.cpp:449-483`、`cluster_faults_test.cpp:80-104`、`append_batch_test.cpp:101-120` | 逐节点：`SetWalStorage`/`SetWalFile`、`SetStateMachine`、`SetSnapshotStore`、`SetClusterPorts`、超时、`RecoverFromWal`、`Start`；**循环结束后**再 `SetTransport` + `StartRaft` |
| P4 内存 transport（不 Start） | `raft_p0_regression_test.cpp:180-187`（`// 只用内存 transport，不需要监听真实 socket`） | `SetClusterPorts` → `SetTransport(InMemoryRaftTransport)` → 超时 → lease 三参 → **直接 `StartRaft()`，不调 `Start()`** |
| P5 重启/恢复 | `durability_test.cpp:197,244`、`snapshot_test.cpp:131-136`、`snapshot_state_test.cpp:349-352`、`symmetric_raft_test.cpp:204-212`、`compaction_test.cpp:141-144` | 新建实例 + 同一 dirs：`SetWalStorage`/`SetWalFile`/`SetSnapshotFile`/`SetHardState` → `RecoverFromWal`/`LoadHardState` → `Start`（**不复用旧实例**，因为 Stop 后不可 Start） |

### 6.3 `Start()` 之前 / 之后的 setter 调用（精确清单）

| 位置 | setter | 顺序 | 备注 |
|---|---|---|---|
| `chunked_snapshot_test.cpp:481` | `SetTransport` | **Start 后**（Start 在 `:471`） | 集群组装完成后统一装配 transport |
| `chunked_snapshot_test.cpp:525` | `SetSnapshotChunkBudget(1)` | **Start 后** | 运行期调优参数，设计如此 |
| `chunked_snapshot_test.cpp:527` | `SetTransport` | **Start 后**（重启节点） | |
| `cluster_faults_test.cpp:102` | `SetTransport` | **Start 后**（Start 在 `:96`） | 同上 |
| `s4_lifecycle_regression_test.cpp:338` | `SetMetrics` | **Start 后**（`Tlk01SetMetricsWhileHttpScrapeNoDeadlock`） | 生产顺序对照（`:314-316`） |
| `s4_lifecycle_regression_test.cpp:378` | `SetMetrics` ×10 | **Start 后** | 与 `Render` 并发 |
| `s4_lifecycle_regression_test.cpp:608-611` | `SetTransport`/`SetStateMachine`/`SetSnapshotStore(nullptr)`/`SetClusterPorts` | **Start 后** | C3 用例：只告警、不改行为，断言 4 条 `setter_after_start` |
| `metrics_test.cpp:151`、`wal_log_test.cpp:420` | `SetMetrics` | **Start 前** | 与生产顺序相反但被允许 |
| `tools/bustub-replica/main.cpp:300` | `SetMetrics` | **Start/StartRaft/HTTP 之后** | 生产顺序 |
| `tools/replicationd/replicationd.cpp:433` | `SetMetrics` | **Start/StartRaft 之后** | 生产顺序 |

### 6.4 与 `ReplicatedWal`（遗留类）的混淆风险

`ReplicatedWal` 有**同名 setter**：`SetHeartbeatMs`/`SetElectionTimeoutMs`（`replicated_wal.h:245-246`）、`SetWalFile`/`SetSnapshotFile`/`SetRaftTransport`/`SetTimeoutMs`/`Shutdown`。以下 8 个 `test/recovery` 文件 + 1 个工具实际测的是它，而不是 `ReplicaServer`：

- `election_test.cpp:80-82`、`compaction_test.cpp:90-93`、`partition_test.cpp:94-96`、`snapshot_test.cpp:63-65`、`log_replication_test.cpp`、`idempotency_test.cpp`、`replication_concurrency_test.cpp`、`wal_file_test.cpp`、`tools/replication-demo/replication-demo.cpp`。
- 同一文件里可能**混用**两类对象（如 `compaction_test.cpp` 既有 `ReplicatedWal wal`，也有 `ReplicaServer fresh`（`:141`）与 `Cluster`（`:50-77`））。盘点/迁移 setter 前必须按接收者变量判归属（本表已按接收者过滤）。

### 6.5 测试未覆盖的构造组合（Phase5 测试的空白）

- 没有测试覆盖"漏 setter"（例如不调 `SetClusterPorts` 直接 `StartRaft` 能否被检测）；`ClusterSize()` 空表时 `StartElection` 静默返回 false（`raft_node.cpp:840`）。
- 没有测试在 `Start()` **之后**调 `SetWalStorage`/`SetWalFile`（语义最危险的两个）；`SetStateMachine` 的运行期调用只出现在 C3 告警用例（`s4_lifecycle_regression_test.cpp:609`，只断言告警、不验证行为）。
- 没有测试覆盖 `SetBindAddress` 的各种取值（仅 `replicationd` 生产路径用到）。
- `SetSqlHandler` 只有 1 个测试（`s4_lifecycle_regression_test.cpp:557`，worker 内 Shutdown 拒绝场景）+ 生产 main；SQL 语义测试走 `sql_replica_service_test.cpp`（直接测 `SqlReplicaService`，不经过 `ReplicaServer`）。
- 计划中的 `replica_facade_test.cpp`（doc12 §5.1 / doc17 T16）**尚未创建**（`docs/整合/16_Phase1-4修改文件清单.md:154` 已登记）。

---

## 7. 可复用的现有异常 / 错误处理

复制层**不使用异常**：`src/replication`、`src/bustub_replica` 内无 `throw`；唯一的 `catch` 在 `src/bustub_replica/bus_tub_storage_engine.cpp:78-141`（BusTub 执行层边界，把 `Exception`/`std::exception` 转成错误串）。错误处理统一为 **`bool` + `std::string *error`** 或**结构化日志**。

### 7.1 `bool + std::string *error` 约定（可直接被 Phase5 Builder 复用）

| 接口 | 声明 | 说明 |
|---|---|---|
| `ReplicaServer::RecoverFromWal/LoadHardState` | `tcp_transport.h:252,310` | 启动恢复失败 → 必须拒绝启动（测试 `fault_injection_test.cpp:123-135` 断言） |
| `WalLog::Open` / `WalFile::Open` | `wal_log.h:50`、`wal_file.h:49` | 打不开目录/文件即失败 |
| `WalStorage::Recover/Append/AppendBatch/RewindTo/Reset` | `wal_storage.h:37-41` | 全部带 `error` |
| `HardState::Load/Save` | `hard_state.h:41,44` | |
| `SnapshotStore::Save/SaveFromFile/Load` | 见 `snapshot_store.h` | 失败计数进 `persist_errors` |
| `WalWriter::Start/Append/AppendBatch/RewindTo/ResetAtBase/TruncateStorage` | `wal_writer.h:54-83` | |
| `HttpServer::Start(std::string*)` | `http_server.h:49`；`http_server.cpp:107-140` | 端口/绑定失败 |
| `ReplicaConfig::LoadFromFile` | `config.h:48`；`config.cpp:57-120` | 未知 key 报错 |
| `ProbeWritableDirectory` | `startup.h:40`；`startup.cpp:39-73` | 目录可写探测（创建→写探针→删） |

### 7.2 启动校验：`ConfigCheck` 家族（Phase5 的现成基础）

- `struct ConfigCheck { errors, warnings; Ok(); }`（`startup.h:29-34`）。
- `ValidateConfig(const ReplicaConfig&)`（`startup.h:37`；`startup.cpp:75-148`）已覆盖：`node_id>=0`、`port 1..65535`、`metrics_port` 合法且 ≠ raft 端口（`:87-89`）、`state_machine` 枚举（`:90-92`）、`snapshot_interval_ms` 需要 `snapshot_dir`（`:93-95`）、`wal_segment_bytes>0`、`election_timeout < 2*heartbeat` 告警、dirs 可写、磁盘空间 < 2×segment 告警、`peers` 端口合法/重复/self 端口不一致告警。
- `FormatConfigCheck`（`startup.cpp:150-159`）→ 一行一条，供 systemd/K8s 收集。
- 已被 `replicationd --check-config`（`replicationd.cpp:175-176,291-316`）和 `test/recovery/startup_test.cpp:29-103` 使用。
- **Phase5 可直接扩展**：把 `ReplicaConfig` 扩到覆盖 `ReplicaServer` 的全部配置（bind/metrics/lease/WAL/快照/超时），把 `ValidateConfig` 作为 Builder 的前置门禁，实现"启动错误在 Build 阶段报出"（doc10 `:659` 验收项）。

### 7.3 结构化日志（生命周期拒绝、持久化失败、setter 冻结）

- API：`Logger::Configure(json, node_id, min_level)`（`log.h:38`）、`Logger::ParseLevel`（`:41`）、`Logger::Event(level, event, initializer_list<{k,v}>)`（`:43`）。
- 现成事件名（Phase5 的错误分类可直接沿用）：
  - `lifecycle_reject`：`op=start/stop/shutdown/start_raft/stop_raft`、`reason=already_started/start_after_stop/from_own_thread/after_stop`（`tcp_transport.cpp:1197,1202,1247,1573`；`raft_node.cpp:752,761,774`）。
  - `setter_after_start`：`op=<setter 名>`、`reason=config_frozen_after_start`（`tcp_transport.cpp:1311`）。
  - `persist_fail`：`op=propose/leader_noop` + index（`raft_node.cpp:1188,1020`）。
  - `snapshot_fail`：`stage=serialize/save`（`snapshot_service.cpp:55,65`）。
  - `snapshot_start`/`snapshot`/`election_win`/`step_down`/`shutdown_begin`/`shutdown_complete`（`snapshot_service.cpp:37`、`raft_node.cpp:1024`、`replicationd.cpp:499`）。
- 测试侧有 `LogCapture`（`s4_lifecycle_regression_test.cpp:566-577`）可作 Builder 告警的断言手段。

### 7.4 故障注入设施（Build/启动失败测试可直接复用）

| 设施 | 位置 | 用途 |
|---|---|---|
| `FaultPlan` + `FaultyWalStorage` | `fault_injection.h:31-60` | 按调用次数注入 append/recover/reset/rewind 失败；`fault_injection_test.cpp:88-102,123-135` |
| `SnapshotStore::SetFaultInjection(n)` | 测试用法 `fault_injection_test.cpp:153` | 快照落盘失败 |
| `FaultyRaftTransport` | `faulty_raft_transport.h:24-28` | RPC 丢弃装饰器；`main.cpp:235` 生产装配默认零故障 |
| `TcpTransport::SetNetworkFaults` | `tcp_transport.h:600` | 运行期网络分区；`s4_lifecycle_regression_test.cpp:411` |
| 端口探针 `PickFreePort` | 各测试文件内部（如 `multi_node_test.cpp:38-56`） | 测试本地工具，**不是**公共 API |

### 7.5 缺口（Phase5 需要补的"错误处理"能力）

1. 没有 `Status`/`Result` 类型：`ReplicaServer::Start()`（`h:211`）只有 bool，无错误串；`main.cpp:280` 只能自造文案。
2. 没有"构建期依赖完整性检查"：`RaftDeps` 15 个钩子全可空（`raft_node.h:53`），漏装配只在运行期表现为"不选举/不持久化"。
3. 没有错误码分层：`main.cpp` 的失败统一 `return 1`（`:232`），把配置错误与运行时错误混同。
4. `SetMetrics` 无注销（R-TH-08），销毁顺序只能靠约定，无法由类型/RAII 保证。

---

## 8. Phase5 直接依赖的 Phase4 残留（T09 / T14）清单

### 8.1 口径

- 任务卡：`docs/整合/17_Phase4后续执行计划.md` T09（`:467-481`）、T14（`:483-493`）；doc17 §6.7 已知限制与豁免（`:754-764`）。
- 权威状态：`docs/整合/20_Phase4完成报告.md:276-279`（R-T09-01/02/03、R-T14-01 均标 ❌ 开放/未执行），其中 R-T09-01 明确写"**Phase 5 前置**"、R-T09-03/R-T14-01 写"Phase 5 修/评估"；`docs/整合/11_Phase1-6检查与剩余问题.md:272-275` 要求"在 Phase 5 前收口或明确豁免"。
- 结论：T09/T14 **均未执行**（代码证据见下）。Phase5 若只做配置/Builder 结构改造，必须显式登记豁免，且**不得**在验收里声称 lease/ReadIndex/快照标号安全。

### 8.2 T09（S5 前置正确性）残留

| ID | 级别 | doc20 状态 | 当前代码证据（行号） | Phase5 影响 / 需要动作 |
|---|---|---|---|---|
| `R-SNAP-10` 快照标号可能落后于内容 | P1 | ❌ 开放（R-T09-01，"Phase 5 前置"） | `SnapshotService::TakeSnapshot` 只在 `take_latch_` 下（`snapshot_service.cpp:27`），`:29` 读 `last_applied`、`:36` 取 term、`:44/:51` 才序列化；`SnapshotContext` 13 个回调（`snapshot_service.h:23-50`）**没有 apply_guard**；`RaftNode::apply_mutex_`（`raft_node.h:542`）没有任何公有访问器（`ApplyLatch()` 返回的是 `apply_latch_`，`raft_node.h:388`） | Builder/App 不会自动修掉；若 Phase5 引入"快照相关配置"（如 `snapshot_interval`）必须先修串行化，否则新配置会放大该缺陷。需加 `apply_guard` 回调（doc17 T09-C1 方案 a）+ T-05 测试 |
| `R-INV-06` no-op/Propose 的 WAL 失败不回滚内存日志 | P2 | ❌ 开放（R-T09-02） | no-op 失败分支 `raft_node.cpp:1011-1023`：只 `persist_errors_++` + `BecomeFollowerLocked(-1)` + return，**没有 `log_.TruncateFrom`**；Propose 失败分支 `raft_node.cpp:1185-1191` 同样没有回滚。对比：follower 冲突路径确实 Truncate（`raft_node.cpp:682`） | 与 Phase5 的"启动恢复/对账"直接相关：重启后 `LastIndex` 可能不一致。Phase5 若做启动校验（Build 阶段探测）会把该差异暴露成启动失败 |
| `R-INV-09` self 进度用内存 LastIndex 而非 persisted | P1 | ❌ 开放（R-T09-03） | `MajorityIndexLocked` 直接传 `log_.LastIndex()`（`raft_node.cpp:496-501`）；`persisted_index_` 只在 `:372/:468/:728/:1195/:1453` 写，从未参与 self 进度 | 单节点/自回包场景 commit 可能越过 WAL 持久点；Phase5 的"单节点默认配置"正是最常走的路径 |
| `R-SNAP-07` 13 回调锁内重入契约 | P1 | 🟨 部分（doc20 §6 R-SNAP-05/06 同批） | 头文件已有总则注释（`snapshot_service.h:71-75`），但**没有逐回调表**；`snapshot_service.cpp:27-79` 仍在 service 锁内回调 `latch_` 用户 | Phase5 若把 SnapshotService 的装配搬进 Builder，契约缺失会变成死锁风险；建议随 T09 一并补表 |
| 测试 T-03/T-04/T-05/T-15 | — | ❌ 未做 | 全仓无"非幂等状态机 + 并发 Propose + 重启对账"用例；`grep -rn "exactly_once\|NonIdempotent\|非幂等" test/` 无命中；现有 `crash_matrix_test.cpp` 不覆盖 doc17 T-03（4 线程×200 条 + 新 server 对账） | Phase5 验收若引用"恢复正确性"，需要这批测试作证据 |

### 8.3 T14（R5：lease / ReadIndex / 多数派确认）残留

| ID | 级别 | doc20 状态 | 当前代码证据（行号） | Phase5 影响 / 需要动作 |
|---|---|---|---|---|
| `R-INV-11` ReadIndex ack 只看 term | P2 | ❌ 未执行（R-T14-01） | `Query` 的严格 ReadIndex 段：`raft_node.cpp:1292-1324`，只排除 `reply.term > term`（`:1308-1318`），其余一律 `acks++`（`:1319`），**不检查 `reply.success`**，也没有 `reply.term == term` 约束 | Phase5 若把 lease/ReadIndex 开关（`SetLeaseReadEnabled` 等）纳入 `ReplicaConfig`，等于把未校验的语义产品化；必须先修或明确豁免 |
| `R-INV-12` ReadIndex 心跳语义注释 | P3 | ❌ 未执行 | 现状：`:1282-1283` 已有"只验证多数派承认本 term、读点取确认后的 commit"的注释雏形，但 doc20 仍按未执行登记；缺"不验证 follower 已含读点"的说明 | 文档级，可随 Phase5 注释订正 |
| `R-INV-13` `peers[peer] <= 0` sentinel | P3 | ❌ 未执行 | `raft_node.cpp:1295`：`if (peer == node_id_ || peers[peer] <= 0) continue;` —— 用端口号当 sentinel；`SetClusterPorts` 注释也写"自己那一项可以留空"（`raft_node.h:281-285`） | Phase5 配置校验（`ValidateConfig` 已有 peers 端口检查）若要支持"留空"，必须改判定为 `peer == node_id_` |
| `R-INV-14` lease 参数未校验、`max_clock_drift_ms_` 死配置 | P1 | ❌ 未执行 | `RaftNode::SetLeaseReadEnabled/SetLeaseDurationMs/SetMaxClockDriftMs` 只赋值（`raft_node.cpp:153-169`）；`max_clock_drift_ms_` 全仓无读取点；`ReplicaServer::SetLeaseReadEnabled` 也无校验（`tcp_transport.cpp:1547-1550`）。**现成可复用逻辑**：`replicationd.cpp:301-311` 已实现 `lease + drift + rtt_margin(20ms) < election_timeout` 校验 | Phase5 配置校验最直接的落点：把该规则搬进 `ValidateConfig`（Build 阶段拒绝），并让 `ReplicaServer`/`RaftNode` 的 setter 失败可报错 |
| `R-INV-15` 三套多数派确认语义不同源 | P2 | ❌ 未执行 | 三处各自实现：CheckQuorum 用 `last_ack_` 时间窗（`raft_node.cpp:803-815`）；ReplicateOnce 用本轮 `round_acks`（`:1046,1053,1092-1093`）；ReadIndex 用 RPC ack 数（`:1292-1325`）；lease 续约复用 `round_acks`（`:1119-1133`）。无公共 predicate | Phase5 若抽 Port/配置开关，会把三套语义一起暴露；建议先抽 `QuorumAckedInCurrentTermLocked(term)`（doc17 T14-C3） |
| 测试 T-09/T-10 | — | ❌ 未做 | `multi_node_test.cpp:258`（ReadIndex 分区）与 `:327`（lease 快路径/回退）已有行为测试，但**没有**"非法 lease 配置被拒"与"伪造 peer 回包 term/success → Query 必须失败"用例 | Phase5 "配置错误测试"（doc10 `:694`）与 T-09 天然重合，可合并 |

### 8.4 Phase5 会碰到、但不在 T09/T14 卡里的相邻残留（doc20 §6 其余项）

| ID | doc20 状态 | 与 Phase5 的关系 | 证据 |
|---|---|---|---|
| R-TH-07 依赖对象析构顺序 / main 早退 UAF | 🟨（"留 Phase 5 `ReplicaApp`"） | **Phase5 的核心动机之一**：Builder/App 必须在 Build 成功即托管依赖，任何早退路径先 Shutdown | `docs/整合/17_Phase4后续执行计划.md:242`；`replicationd.cpp:340-345` vs `:333`；§5.2 |
| R-TH-08 指标 lambda 捕获 this 无法注销 | 🧊（"注销句柄留 Phase 5"） | `SetMetrics` 无 unregister；App 需要固定 registry/server 寿命顺序 | `docs/整合/17_Phase4后续执行计划.md:243`；§4.3 |
| R-INV-10 commit 靠轮询推进 | ❌ 延后 Phase 5 | 不在配置改造范围，但 App 的 Shutdown 延迟指标与之相关 | doc17 `:213` |
| R-SNAP-05/06 staging 键/早退语义 | 🟨 已豁免到 Phase 5/6 | 若 Phase5 引入快照后端配置会碰到 | doc20 `:282` |
| R-B5-01 `log_append_latch_` 覆盖 fsync | 🟨 已决策（方案 A） | 配置里的并发度/吞吐参数不能承诺 | doc20 `:281` |
| R-CI-01 `ci.sh` 缺 target | 🟨 | 实测 `scripts/linux/ci.sh:30` 共 **38** 个 target，`s4_lifecycle_regression_test` **不在**其中（`log_recovery_test` 已在）；新 `replica_facade_test` 需补 target | `scripts/linux/ci.sh:30`；`grep -c s4_lifecycle scripts/linux/ci.sh` = 0 |
| R-WIN-02 墙钟 benchmark flake | 🟨 已归因 | Phase5 验收若跑 Windows 全量需登记该 flake | doc20 `:274` |

### 8.5 Phase5 验收"不得声称"的内容（建议直接抄进任务卡）

- 不得声称"lease/ReadIndex 安全性已增强"——T14 未执行（`R-INV-11..15` 全部开放）。
- 不得声称"快照标号与内容一致"——`R-SNAP-10` 未修（`SnapshotService::TakeSnapshot` 无 apply 串行）。
- 不得声称"崩溃/重启后 LastIndex 一致"——`R-INV-06`/`R-INV-09` 未修。
- 不得声称"零 flake / 全平台全绿"——沿用 doc20 §0 的边界。

---

## 9. Phase5 目标 vs 现状（doc10 / doc11 清单）

| doc10/doc11 目标 | 现状 | 证据 | 差距 |
|---|---|---|---|
| 新增 `ReplicaConfig`（main 参数解析 → 配置） | 已存在同名 `ReplicaConfig`（replicationd 的 key=value 配置）+ `ConfigCheck` 校验 | `config.h:26-49`、`startup.h:29-43` | **命名冲突**；字段集不含 `ReplicaServer` 的 bind/metrics/lease/连接数等 |
| 新增 `ReplicaBuilder::Build()` 创建所有组件 | 不存在；装配逻辑分散在 2 个 main（`main.cpp:227-300`、`replicationd.cpp:318-433`） | §2、§6.2 | Builder 需要吸收 12 类依赖 + 15 个借用钩子 + 生命周期顺序 |
| 新增 `ReplicaApp` | 不存在；`ServerSqlConsensus` 适配器仍在 `main.cpp:113-132`，SQL 状态机/服务/HTTP 组装仍在 main | `main.cpp:113-132,210-300`；doc11 `:51`、doc16 `:153,423`（G1） | App 需拥有：server、state machine、sql service、SQL consensus 适配器、WAL、快照、hard state、transport、HTTP、registry、txn_monitor |
| 旧 setter 内部转发到 app（兼容一个版本） | 未开始；setter 目前直接改 `ReplicaServer`/`RaftNode` 字段 | §1.2 | 需要"双写入口"设计与 C15-8 冻结语义一致 |
| "构造后漏 setter"检测 | 不存在；`RaftDeps` 全可空，漏装配静默退化 | `raft_node.h:53`；§4.2 | Builder 可用 required-set + `ConfigCheck` 实现 |
| 嵌入式/测试/生产三种 assembly 统一入口 | 不存在；测试有 ≥6 种手写范式（§6.2），生产有 2 套 main | §6.2、§2 | 需要 3 种预设（`Embedded`/`Test`/`Production`）而不是 1 种 |
| main 只做参数解析 | 未达成：`main.cpp` 430 行里 `210-328` 全是装配 | `main.cpp` | Phase5 目标 |
| 启动错误在 Build 阶段报出 | 当前错误分散在 `WalLog::Open`/`HardState::Load`/`RecoverFromWal`/`Start`；`Start()` 只有 bool | §5.3、§7.1 | `ValidateConfig` 可复用，但需要覆盖新字段 |
| 新测试用 builder 构建 3 节点 | 不存在；现有 3 节点测试手写 `Cluster`（`multi_node_test.cpp:70-187`、`s4_lifecycle_regression_test.cpp:215-250`） | §6.2-P3 | `replica_facade_test.cpp` 未创建 |

---

## 10. 复核命令（只读，可复现本文所有结论）

```bash
# 1) setter 声明（应输出 20 个公有 Set*）
grep -n "void Set[A-Z]" src/include/replication/tcp_transport.h

# 2) setter 实现中带运行期告警的 9 个 + 告警函数
grep -n "WarnSetterAfterStart" src/replication/tcp_transport.cpp

# 3) main.cpp 的装配/失败路径
grep -n "server\.Set\|server\.Start\|server\.Shutdown\|shutdown_and_fail\|return " tools/bustub-replica/main.cpp

# 4) replicationd 早退（server 构造于第 333 行）
awk 'NR>333 && /return [0-9]+;/' tools/replicationd/replicationd.cpp

# 5) 现有配置/校验设施
grep -rn "ReplicaConfig\|ValidateConfig\|FormatConfigCheck" src tools test --include=*.h --include=*.cpp

# 6) 环境变量（复制层应为空）
grep -rn "getenv" src tools test --include=*.cpp --include=*.h

# 7) T09 未修点（应看到 496-501、1011-1023、1185-1191、snapshot_service.cpp:23-59）
grep -n "MajorityIndexLocked\|log_.TruncateFrom\|TakeSnapshot" src/replication/raft_node.cpp src/replication/snapshot_service.cpp

# 8) T14 未修点（应看到 1292-1325、1295、153-169）
grep -n "max_clock_drift_ms_\|peers\[peer\] <= 0\|acks++" src/replication/raft_node.cpp

# 9) 测试构造点
grep -rn "ReplicaServer [a-zA-Z_]*{\|make_unique<ReplicaServer>" test tools --include=*.cpp | wc -l

# 10) CI target 数（当前 38，s4_lifecycle_regression_test 不在）
sed -n '30p' scripts/linux/ci.sh | tr ' ' '\n' | grep -c "_test"
```

---

## 附录 A：本文引用的关键位置索引

| 主题 | 位置 |
|---|---|
| ReplicaServer 公有 API 与生命周期契约 | `src/include/replication/tcp_transport.h:194-419`；C15-8 推荐顺序 `:166-170`；Lifecycle 枚举 `:481-490` |
| ReplicaServer 实现（装配/网络/SQL/指标） | `src/replication/tcp_transport.cpp:1127-1894`（构造 `1127`、dtor `1184`、Start `1190`、Stop `1244`、告警 `1299`、setter 区 `1327-1560`、Shutdown `1570`、ServeLoop `1682`、ServeConnection `1728`；之后是 `TcpTransport` 客户端） |
| RaftNode 配置/租约/持久化 | `src/include/replication/raft_node.h:174-424`；字段 `:492-597`；默认值 `:571-580` |
| RaftNode 实现 | `src/replication/raft_node.cpp:132-169`（配置 setter）、`496-514`（多数派/commit）、`747-787`（StartRaft/StopRaft）、`985-1031`（no-op）、`1140-1237`（Propose）、`1239-1365`（Query） |
| SnapshotService | `src/include/replication/snapshot_service.h:23-50`（13 回调）、`:71-75`（R-SNAP-07 契约）；`src/replication/snapshot_service.cpp:21-70`（TakeSnapshot） |
| 现有配置/校验设施 | `src/include/replication/config.h:26-49`、`src/replication/config.cpp:57-120`、`src/include/replication/startup.h:29-43`、`src/replication/startup.cpp:39-159` |
| SQL 侧装配 | `src/include/bustub_replica/sql_replica_service.h:27-71`（`SqlConsensusPort`）、`src/include/bustub_replica/sql_state_machine.h:33-108`、`src/bustub_replica/sql_state_machine.cpp:72-83`（storage 创建） |
| 工具 main | `tools/bustub-replica/main.cpp:134-430`、`tools/replicationd/replicationd.cpp:80-538` |
| 构建接入 | `src/replication/CMakeLists.txt:1-22`（OBJECT 库源文件清单）、`tools/bustub-replica/CMakeLists.txt:1-3`、`tools/replicationd/CMakeLists.txt:1-3`、`test/CMakeLists.txt:5`（测试自动 glob）、`scripts/linux/ci.sh:30`（38 个显式 target） |
| Phase4 残留权威登记 | `docs/整合/20_Phase4完成报告.md:267-285`、`docs/整合/17_Phase4后续执行计划.md:467-493,758-763`、`docs/整合/11_Phase1-6检查与剩余问题.md:173-190,243,272-275` |
