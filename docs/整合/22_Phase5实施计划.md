# 22 Phase 5 实施计划（ReplicaConfig / ReplicaBuilder / ReplicaApp · Composition Root）

> **文档编号**：22（Phase 5 实施计划 / 装配层收口方案）
> **时间**：2026-11-27 21:10–21:40（Asia/Shanghai）
> **性质**：**只读规划**。本次唯一写入是本文件；未修改任何源码 / 测试 / `CMakeLists.txt` / `build/`。
> **上游文档**：[`10_PortsAdapters具体改造方案.md`](10_PortsAdapters具体改造方案.md)（Phase 5 目标草案）、
> [`11_Phase1-6检查与剩余问题.md`](11_Phase1-6检查与剩余问题.md)（Phase 5 缺口）、
> [`12_RaftNode拆分方案.md`](12_RaftNode拆分方案.md)（61 API / Facade 边界）、
> [`15_Raft锁序与线程契约.md`](15_Raft锁序与线程契约.md)（C15-1…C15-10）、
> [`17_Phase4后续执行计划.md`](17_Phase4后续执行计划.md)（T09 / T14 任务卡）、
> [`20_Phase4完成报告.md`](20_Phase4完成报告.md)、[`21_Phase4最终审计.md`](21_Phase4最终审计.md)（最终树与开放风险）、
> [`23_Phase5现状盘点.md`](23_Phase5现状盘点.md)（**并行只读盘点**：逐 setter 接收者 / Start 后调用点 / 所有权细节；
> 本文 §1.2 是"计划视角"的汇总，精确到接收者的计数以 doc23 为准）。
> **输入源码（本次逐行阅读）**：`src/include/replication/tcp_transport.h`（660 行）、
> `src/replication/tcp_transport.cpp`（2463 行，重点 1127–1650 / 2463）、`src/include/replication/raft_node.h`（599 行）、
> `src/include/replication/snapshot_service.h`（143 行）、`src/include/replication/config.h`（51 行）、
> `src/replication/config.cpp`、`src/include/replication/startup.h` / `src/replication/startup.cpp`、
> `tools/bustub-replica/main.cpp`（430 行）、`tools/replicationd/replicationd.cpp`（538 行）、`scripts/linux/ci.sh`（210 行）。
> **口径**：Phase 4 最终状态以 doc20 / doc21 为准；本文的"现状"数字均为 2026-11-27 21:1x 工作区实测（只读命令见附录 B）。
> **证据根**：`artifacts/ci/t16_s6/`（R6_after 4 文件 SHA256、`public_api_61.txt`、`verify_s6.py`）、
> `artifacts/ci/t16_s6/before/`（R6_before 快照）、`artifacts/rollback/R3_after_20261127/`。

---

## 0.0 Phase 5 最终状态回填（2026-11-28 02:40）

> **本文是计划，不是完成报告。** 执行结果与最终数字以 [`24_Phase5完成报告.md`](24_Phase5完成报告.md) 为准；
> 下文正文保留计划时点口径（§9 的"45 target"/"5 个测试文件"等已被实际执行修正）。

| 计划项 | 最终结果 |
|---|---|
| P0 + S1–S7 | **全部完成**（2026-11-27 22:57 P0 → 2026-11-28 02:05 S7；S7 后补 Windows 4 例测试侧修复） |
| `ReplicaConfig` | 27 字段（14 旧 + 13 新），单一配置源；`ValidateConfig` 唯一校验入口 |
| `ReplicaBuilder` | 158 + 468 行；14 阶段固定顺序 + 漏装配检测 + one-shot + `WithOwnedRuntime` |
| `ReplicaApp` | 327 + 423 行；composition root / 生命周期 / 幂等 Stop / `Run()` 三模式 |
| `main.cpp` | **430 → 76 行**（≤120）；`options.{h,cpp}` 83 + 245 行；15 旧 flag 全保留 + 3 新 flag |
| 测试文件 | 实际新增 **6 个**（计划 5 个 + `replica_sql_e2e_test`）；`startup_test` 扩写 +5 例 |
| `ci.sh TARGETS` | **46**（38 + 8；计划 §8.3 曾估 45，实际 +`replica_sql_e2e_test`） |
| 全量 CI | 14/14 PASS；46 target × **283 用例**（四构建 1132 次执行，0 失败）；coverage **83.7% 行 / 93.6% 函数 / 51.5% 分支** |
| Windows | reconfigure + 重建 97/97 步 0 error/0 warning；首轮 44/46 target 全绿，4 例平台语义失败 → S7 后测试侧修复，2 target ×3 轮全绿（未重跑 46 target 全量） |
| DoD D1–D11 | 见 doc24 §0.1；D9 以"S7 后修复 + 2 target ×3 轮复验"口径通过 |
| 门禁脚本 | `scripts/phase5/verify_phase5.py`（45 项静态门禁）+ `scripts/linux/verify_phase5.sh`（静态 + 3 节点 e2e）已正式落位 |

**偏差登记**：① S1/S6 计划中的两个门禁脚本当时未落地到 `scripts/`（S1 指令限定只写 artifacts），本次收口补齐；
② S1 的 `ci.sh TARGETS +2` 未在 S1 执行，S6 一次性补到 46（`log_recovery_test`/`s4_lifecycle_regression_test` 移到列表尾部）；
③ 测试文件命名实际为 `replica_embedded_test.cpp` / `replica_no_setter_after_start_test.cpp`
（计划写作 `replica_app_embedded_test.cpp` / `replica_app_no_setter_after_start_test.cpp`）；
④ full CI 实际 1025 s，超 §8.6 预算 380–480 s，D4 矩阵调整待后续决定。


## 0. 结论（先看 12 条）

1. **Phase 5 = 装配层收口，不是算法改造**：把 `ReplicaServer` 的"20 个 setter + 手工顺序 + main 里的
   组件 `new`" 收口为 `ReplicaConfig`（声明式配置）→ `ReplicaBuilder`（唯一构造入口）→
   `ReplicaApp`（composition root：所有权 / 生命周期 / 启动停机 / 运行模式）；**Raft 算法、wire、disk、
   61 个兼容公有 API 全部不动**（§10.1）。
2. **现状盘点（§1.2，全部实测）**：`ReplicaServer(int id, int port)` 只有 2 个构造参数；
   公有段 65 条声明 = 4 条特殊成员 + **61 个兼容 API**；其中 **20 个装配 setter + 1 个 RPC 式
   `SetPeerFaults`**；`tools/bustub-replica/main.cpp` 430 行里约 60% 是装配 / 生命周期 / 早退清理；
   启动顺序散落 12 段；`ReplicaServer` 构造函数内直接写死 **13 个 `SnapshotContext` 回调**；
   `RaftNode` 有 **15 个借用钩子**（`RaftDeps`）。
3. **关键取舍 1：不新建 `replica_config.h`，扩展已有 `config.h`**。全仓已存在
   `bustub::replication::ReplicaConfig`（`src/include/replication/config.h:26`，被 `config.cpp`、
   `startup.cpp`、`replicationd.cpp`、`metrics_test.cpp`、`startup_test.cpp` 使用）。doc10 §5 建议的
   `src/include/replication/replica_config.h` 会造成**同名结构 / ODR 冲突 / 双配置源**；
   Phase 5 在现有结构上**加字段 + 扩校验**（§3），保持 `replicationd --config` 的 key 全部兼容。
4. **关键取舍 2：`ReplicaBuilder` / `ReplicaApp` 放 `src/bustub_replica/`（上层），不放 doc10 建议的
   `src/replication/`**。当前依赖方向是 `bustub_replica → replication`（`src/bustub_replica` 有 6 处
   include replication 头，`src/replication` 反向 include `bustub_replica` = **0 处**，附录 B 可复现）；
   若把"组合根"放进 replication 层，会制造 `replication → bustub_replica` 的循环层依赖。
   Builder/App 用下层接口组装 Raft/存储，符合 Ports & Adapters 方向。
5. **关键取舍 3：`ReplicaServer` 零改动**。不删 setter、不改签名、不改语义（C15-8 的"运行期 setter 仅告警"
   继续保留）；"内部化"在本文的口径是**调用面收口**——Phase 5 新路径只经 Builder 调用，旧 API 保留给
   21 个既有测试文件 + 2 个工具（doc20 口径；本次实测 24 个测试文件引用 `ReplicaServer`）（§6）。这样 61 API / 65 条公有声明的兼容面不受影响。
6. **T09 / T14 前置判定（§1.4）**：**T09 必须前置**（doc20 §6 R-T09-01/02/03 与 doc21 §8.2 P1 双重登记）；
   **T14 推荐前置**，允许 lead 书面豁免降级为"Phase 5 后单独任务 + 不声称 lease/ReadIndex 安全"。
   二者与 Phase 5 主体文件**基本不相交**（Phase 5 不改 `tcp_transport.*` / `raft_node.*`），
   但 **S1 基线快照必须在 P0（T09→T14）之后冻结**；P0 不得与 Phase 5 混在同一个提交/回滚单元里。
7. **setter 迁移分类（§6）**：21 条全部保留；**5 条保留**（`SetMaxConnections` / `SetSnapshotChunkBudget` /
   `SetSqlHandler` / `SetMetrics` / `SetPeerFaults`）、**15 条内部化**（Builder 装配期独占调用）、
   **1 条废弃候选**（`SetWalFile`，等价别名，文档标记但不删除、不加 `[[deprecated]]`）。
8. **main.cpp 430 → 目标 ≤ 120 行（§7）**：参数解析/默认路径下沉到新增 `tools/bustub-replica/options.{h,cpp}`；
   一次性 SQL / 交互 / `--serve` 三种运行模式下沉到 `ReplicaApp::Run()`；`shutdown_and_fail` 的
   手工早退清理由 `ReplicaApp` 的 RAII 析构取代（同时关闭 doc13 R-TH-07 / doc21 R-10 的 UAF 缺口）。
9. **测试（§8）**：新增 5 个测试文件（`replica_config_test` / `replica_builder_test` / `replica_app_test` /
   `replica_app_no_setter_after_start_test` / `replica_app_embedded_test`，约 40 个用例）+ 扩写
   `startup_test`；`ci.sh TARGETS` **38 → 45**（+5 新增，+2 既有缺口 `log_recovery_test`、
   `s4_lifecycle_regression_test`）；Windows 需 **reconfigure**（`test/*test.cpp` 是 `file(GLOB_RECURSE)`）。
10. **执行（§9）**：**P0（T09→T14）+ S1–S7 共 8 步**，每步给出写范围 / 验收命令 / 回滚点 / 依赖。
    估时：P0 1.5–2.5 人日 + 主体 6–7 人日。
11. **不改变项（§10.1）**：wire 帧与消息（`kMagic=0x314C5242`、wire `kProtocolVersion=3`、39 个
    `Encode*/Decode*`）、disk（WAL / SnapshotStore MANIFEST v2 / SnapshotFile / HardState / SqlCommand
    v2·v3 / SQP5）、61 API、Raft 单锁 `latch_` 与 C15 锁序、thread 归属、根 `CMakeLists.txt`、
    `replicationd` 行为。Phase 5 完成后 `verify_s6.py` 的"公有段逐字不变"判据仍应 PASS（附录 B 给出替代脚本）。
12. **边界**：本文是计划，不是完成报告。Phase 5 的完成必须由 S7 的全量 CI + 新测试 + e2e 脚本签字；
    **T09/T14 未闭环（或未正式豁免）时，不得声称"Phase 5 完成且正确性风险清零"**；也不能声称生产级分布式 SQL。

---

## 1. Phase 5 目标与边界

### 1.1 目标（DoD 定义）

| # | 交付物 | 验收定义（可执行） | 不包含 |
|---|---|---|---|
| 1 | `ReplicaConfig` | 单一结构体：`ReplicaConfig` 字段表（§3.3）+ `ValidateConfig` 校验；`--check-config` 在 Build 前拒绝坏配置；`replicationd` 现有 key 全兼容 | 不引入 JSON/YAML 依赖；不做动态热更新 |
| 2 | `ReplicaBuilder` | 唯一构造入口：`Build(config, error) -> std::unique_ptr<ReplicaApp>`；**Builder 之外的新代码 0 次 setter 调用**；装配顺序固定并有漏装配检测（§4） | 不替换 `ReplicaServer` 的公有 API；不做依赖注入容器 |
| 3 | `ReplicaApp` | composition root：拥有全部组件 + 生命周期状态机 + 幂等 Stop + 运行模式；析构后无任何后台线程/socket 存活（ASan/TSan + 看门狗测试） | 不接管 Raft 算法；不做进程信号处理（Phase 5 保持现状） |
| 4 | `main.cpp` 收缩 | 430 行 → ≤ 120 行；只做"参数 → 配置 → Build → Start/Run → 返回码"；CLI 契约逐项保持（§7.5/§7.6） | 不改 `replicationd`（§1.3 出界项） |
| 5 | 测试门禁 | 5 个新测试文件 + `startup_test` 扩写 + `ci.sh TARGETS` 45；quick/full CI、ASan/TSan/UBSan/Valgrind、coverage 门槛不退（§8） | 不改既有测试文件（40 个测试文件、24 个引用 `ReplicaServer`）的用例语义 |
| 6 | 文档/证据 | 本计划 + 完成报告（建议 doc24；doc23 已被并行只读盘点占用）、`00_总纲` 登记、`artifacts/ci/p5_*` 快照与验收日志 | 不重写 doc10/11 历史结论（只回填状态） |

### 1.2 现状盘点（`ReplicaServer` 的构造参数 / 全部 Set* / 启动顺序 / 依赖）

#### 1.2.1 构造参数（2 个）

`ReplicaServer(int id, int port)`：声明 `tcp_transport.h:196`，定义 `tcp_transport.cpp:1127`。
构造函数体做 6 件事（都只做装配，不启动线程）：

| 段 | 行号 | 内容 |
|---|---|---|
| 1 | `tcp_transport.cpp:1130` | `raft_node_.SetNodeId(id)`（选举偏置 `id*47ms` 与多数派下标） |
| 2 | `:1132` | `raft_node_.Deps().stopping = &stopping_`（Facade 拥有停机标志，RaftNode 只读） |
| 3 | `:1133-1150` | 构造并设置 **13 个 `SnapshotContext` 回调**（`last_applied` / `term_at` / `base_index` / `compact_raft_log` / `compact_wal` / `current_term` / `node_id` / `peer_count` / `on_higher_term` / `on_snapshot_sent` / `adopt_leader` / `last_log_index` / `install_base`），全部闭包捕获 `this` |
| 4 | `:1151-1161` | `snapshot_service_ = make_unique<SnapshotService>()` + `SetContext` + `SnapshotMetrics`（6 个快照指标 + `persist_errors`） |
| 5 | `:1163-1166` | `Deps().snapshot_service` / `install_snapshots_total` |
| 6 | `:1168-1181` | 7 个 S5d 钩子：`snapshot_send_latency` / `fill_append_entries` / `lifecycle_latch` / `is_server_thread` / `mark_server_thread` / `raft_start_allowed`（其中 `deps_.fill_append_entries` 指向 `tcp_transport.cpp` 内部自由函数） |

结论：构造函数已经把 **13 个回调 + 15 个借用钩子** 全部写死在 Facade 里，且 `ReplicaServer` 不是可移动/可拷贝对象
（copy 被 delete，`tcp_transport.h:199-200`）。Phase 5 的 Builder 只需要**调用这个构造 + setter**，不要改构造签名——
这是把风险压到最低的边界（§2.3）。

#### 1.2.2 全部 `Set*` 清单（20 个装配 setter + 1 个 RPC 式 `SetPeerFaults`）

> **计数口径**：下表"现有调用方（文件数）"是 `grep -rl "\.SetXxx(" test/ tools/` 的**粗计数**，
> 接收者可能是 `ReplicaServer`，也可能是遗留类 `ReplicatedWal` 的同名 setter（doc23 §0.9 已盘点：
> 8 个 `test/recovery` 文件 + `tools/replication-demo` 使用 `ReplicatedWal`）。精确到"`ReplicaServer` 接收者 /
> Start 后调用点"的计数以 [`23_Phase5现状盘点.md`](23_Phase5现状盘点.md) §1 为准；
> 本表的用途是判断**迁移影响面**（这些文件在 Phase 5 中都不改，继续走旧路径），分类不受接收者影响。

| # | API（`tcp_transport.h` 行号） | 实现位置 / 形态 | 装配/写入对象 | 运行期是否 `WarnSetterAfterStart` | 现有调用方（文件数，粗计数） |
|---|---|---|---|---|---|
| 1 | `SetMaxConnections(std::size_t)` :234 | 内联 | `max_connections_`（原子） | 否 | 1（`replication_protocol_test`） |
| 2 | `SetWalStorage(WalStorage *)` :248 | cpp:1327 | `wal_storage_` + 重建 `wal_writer_` + `Deps().wal_storage/wal_writer` | **是** | 6（`chunked_snapshot` / `fault_injection` / `snapshot_state` / `wal_log` / `replicationd` / `main`） |
| 3 | `SetWalFile(WalFile *)` :250 | cpp:1340（等价别名） | 转发 `SetWalStorage` | 是 | 5（`append_batch` / `compaction` / `durability` / `snapshot` / `wal_file`） |
| 4 | `SetSnapshotFile(SnapshotFile *)` :261 | 内联 | `snapshot_file_` + `Deps().snapshot_file` | 否 | 4（`compaction` / `snapshot` / `wal_log` / `replicationd`） |
| 5 | `SetSqlHandler(SqlHandler)` :271 | 内联 | `sql_handler_`（`std::function`） | 否 | 2（`s4_lifecycle_regression` / `main`） |
| 6 | `SetStateMachine(StateMachine *)` :273 | cpp:1359 | 新建 `StateMachineHost` + `Deps().state_machine_host` | **是** | 8（`chunked_snapshot` / `fault_injection` / `metrics` / `snapshot_state` / `raft_p0_regression` / `s4_lifecycle` / `replicationd` / `main`） |
| 7 | `SetSnapshotStore(SnapshotStore *)` :275 | cpp:1348 | `snapshot_store_` + `snapshot_service_->SetStore` + `Deps().snapshot_store` | **是** | 7（`chunked_snapshot` / `fault_injection` / `snapshot_state` / `raft_p0_regression` / `s4_lifecycle` / `replicationd` / `main`） |
| 8 | `SetSnapshotChunkBudget(int)` :297 | 内联 | `snapshot_service_->SetChunkBudget` | 否 | 1（`chunked_snapshot_test`） |
| 9 | `SetHardState(HardState *)` :305 | 内联 | `hard_state_` + `Deps().hard_state` | 否 | 3（`durability` / `replicationd` / `main`） |
| 10 | `SetClusterPorts(std::vector<int>)` :342 | cpp:1526 | `RaftNode::SetClusterPorts`（重置 per-peer 进度、失效 lease、重置 deadline） | **是** | 9（`append_batch` / `auth` / `fault_rpc` / `metrics` / `prevote` / `raft_p0_regression` / `s4_lifecycle` / `replicationd` / `main`） |
| 11 | `SetTransport(RaftTransport *)` :344 | cpp:1531 | `RaftNode::SetTransportLocked` + `snapshot_service_->SetTransport` | **是** | 9（同上） |
| 12 | `SetAuthToken(std::string)` :347 | cpp:1540 | `auth_token_`（入站认证） | **是** | 5（`auth` / `replicationd` / `raftctl` / `main`×2，即 bustub-replica 与 bustub-sql-client） |
| 13 | `SetFaultInjectionEnabled(bool)` :350 | 内联 | `fault_injection_enabled_` | 否 | 2（`fault_rpc_test` / `replicationd`） |
| 14 | `SetLeaseReadEnabled(bool)` :353 | cpp:1547 | `RaftNode::SetLeaseReadEnabled` | **是** | 2（`raft_p0_regression` / `replicationd`） |
| 15 | `SetLeaseDurationMs(int)` :354 | cpp:1552 | `RaftNode::SetLeaseDurationMs` | **是** | 2（同上） |
| 16 | `SetMaxClockDriftMs(int)` :355 | cpp:1557 | `RaftNode::SetMaxClockDriftMs` | **是** | 2（同上） |
| 17 | `SetBindAddress(std::string)` :365 | 内联 | `bind_address_` | 否 | 1（`replicationd`） |
| 18 | `SetMetrics(MetricsRegistry *)` :378 | cpp:1429（32 + per-peer 注册） | `metrics_` + Raft/Snapshot/RPC/peer 指标注册 | 否 | 5（`metrics` / `wal_log` / `s4_lifecycle` / `replicationd` / `main`） |
| 19 | `SetHeartbeatMs(int)` :381 | 内联转发 | `RaftNode::SetHeartbeatMs` | 否 | 12 |
| 20 | `SetElectionTimeoutMs(int)` :382 | 内联转发 | `RaftNode::SetElectionTimeoutMs` | 否 | 12 |
| — | `SetPeerFaults(PeerFaultsRequest)` :419 | cpp:1618 | **RPC 入口**（不是装配 setter）：`transport->SetNetworkFaults` | — | 1（`fault_rpc_test`） |

补充：20 个 setter 里 **9 个**直接调用 `WarnSetterAfterStart`（`SetWalStorage` / `SetSnapshotStore` / `SetStateMachine` /
`SetClusterPorts` / `SetTransport` / `SetAuthToken` / `SetLeaseReadEnabled` / `SetLeaseDurationMs` / `SetMaxClockDriftMs`）；
`SetWalFile` 经 `SetWalStorage` **间接告警**；其余 10 个内联/转发 setter 运行期修改**不告警**
（C15-8 现状，Phase 5 不改语义，见 §6.4）。

#### 1.2.3 启动顺序（现状：`tools/bustub-replica/main.cpp` 430 行逐段实测）

| 阶段 | 行号 | 动作 | 依赖/约束 |
|---|---|---|---|
| A1 | 134–181 | 解析 CLI（15 个 flag：`--id/--port/--peers/--db/--raft-data/--snapshot-dir/--hard-state/--sql/--auth-token/--pid-file/--archive-dir/--wait-ms/--metrics-port/--interactive/--serve`） | 无 |
| A2 | 183–200 | 推导默认路径 `artifacts/sql-replica/node<id>/{bustub.db,raft,snap,hard_state.bin}` + `create_directories` | 工具策略，不应下沉到库 |
| A3 | 202–208 | `Logger::Configure` + 写 pid 文件 | 进程级副作用 |
| A4 | 210 | `ReplicaServer server{id, port}` | 构造只装配（§1.2.1） |
| A5 | 211–219 | `SqlCommandStateMachine` + `MetricsRegistry` + `ServerSqlConsensus` + `SqlReplicaService` + `RegisterMetrics` + `sql_fenced`/`sql_apply_lag` gauge | 状态机对象必须在 A8/A9 前存在 |
| A6 | 227–233 | 定义 `shutdown_and_fail` lambda（HTTP 先停 → `server.Shutdown()`） | 早退路径手工清理（R-TH-07） |
| A7 | 234–241 | `TcpTransport` + `FaultyRaftTransport` + `transport.SetAuthToken` + `server.SetAuthToken` | 双端认证 |
| A8 | 242–245 | `SetStateMachine` + `SetSqlHandler` | 状态机必须在 `RecoverFromWal` 前挂上 |
| A9 | 247–259 | `WalLog(raft_dir)` + `SetArchiveDir` + `Open`；`SnapshotStore` + `CleanupBroken`；`SetSnapshotStore`；`SetWalStorage`（创建 `WalWriter`） | 快照/状态机先挂（replicationd.cpp:348 注释同口径） |
| A10 | 261–275 | `RecoverFromWal` → `HardState::Load` → `SetHardState` → `LoadHardState` | 恢复必须在 Start 前；`RecoverFromWal` 会启动 WalWriter IO 线程 |
| A11 | 277–278 | `SetClusterPorts` + `SetTransport` | per-peer 容器与出站 RPC 在 StartRaft 前就绪 |
| A12 | 279–283 | `server.Start()` → `server.StartRaft()` | Start 成功才允许 StartRaft |
| A13 | 284–299 | 创建 `HttpServer`、注册 `/metrics` `/healthz` `/readyz`、`Start` | HTTP 必须晚于 server 生命周期开始 |
| A14 | 300 | `server.SetMetrics(&metrics)` | 在 `SetClusterPorts`/`SetTransport` 之后注册 per-peer/RPC 指标；**B1 要求在 `latch_` 外注册** |
| A15 | 302–328 | 启 `txn_monitor` 线程（切主时 abort 旧事务） | 依赖 `server.GetRole()/Propose` 与状态机 |
| A16 | 330–419 | `wait_leader` + one-shot/interactive/`--serve` 三种运行模式 | 输出契约见 §7.6 |
| A17 | 421–428 | 停 `txn_monitor` → `http->Stop()` → `server.Shutdown()` | 固定停机顺序 |

对照 C15-8（`tcp_transport.h:166-170`）推荐顺序：
`装配 Set* → RecoverFromWal → LoadHardState → SetClusterPorts/SetTransport/超时参数 → Start() → StartRaft() → SetMetrics() → HTTP::Start()`。
现状与推荐顺序**基本一致**，唯一差异是 main 把 HTTP::Start 放在 SetMetrics 之前（A13 vs A14）；
Phase 5 的 Builder/App 按**现状顺序**固化（避免行为变化），并把"为什么这个顺序"写成 Builder 的不变量（§4.3）。

`tools/replicationd/replicationd.cpp` 的顺序（作为第二个真实调用方，Phase 5 不迁移但要兼容）：
`ReplicaConfig::LoadFromFile`（`config.h`）→ 安全参数检查（lease）→ `MetricsRegistry` → `TcpTransport` +
`SetPeerAddress` → `ReplicaServer` → `SetBindAddress/SetAuthToken/SetFaultInjectionEnabled/SetLease*/` →
`SetStateMachine`+`SetSnapshotStore` → WAL/SnapshotFile → `SetWalStorage` → `RecoverFromWal` →
`SetHardState`+`LoadHardState` → `SetClusterPorts/SetTransport/SetElectionTimeoutMs/SetHeartbeatMs` →
`Start` → `StartRaft` → `SetMetrics` → HTTP。与 main 的差异：无 SQL/事务监控、v1 单文件快照、
`--check-config`、snapshot_interval 线程；这些差异正是 Phase 5 **只迁移 bustub-replica** 的原因（§1.3）。

#### 1.2.4 停机顺序（现状）

- 外层：`txn_monitor_stop=true → join → http_server->Stop() → server.Shutdown()`（`main.cpp:421-428`）。
- `ReplicaServer::Shutdown()`（`tcp_transport.cpp:1570-1592`）：`stopping_=true → StopRaft() → Stop() → wal_writer_->Stop() → shutdown_done_=true`。
- `ReplicaServer::Stop()`（`:1244-1297`）：`stopping_=true` → `lifecycle_latch_` → `kStopping` → join accept 线程 →
  close listen → `shutdown()` 所有连接 → join workers → `kTerminated`。
- `ReplicaServer::~ReplicaServer()` 调 `Shutdown()`（`:1184-1188`）；`shutdown_done_` 让析构期二次调用直接返回，避免碰已析构依赖。
- 早退路径：`shutdown_and_fail`（`main.cpp:227-233`）在 `server` 构造后任何错误都在局部对象析构前显式
  HTTP→Shutdown，规避"依赖对象先于 server 析构"的 UAF（doc13 R-TH-07 / doc17 §R-TH-07）。

#### 1.2.5 依赖所有权（`ReplicaServer`）

| 依赖 | 所有权 | 装配入口 | 生命周期要求 |
|---|---|---|---|
| `RaftNode raft_node_` | 值成员（拥有全部 Raft 状态/锁/线程/指标） | 构造默认构造 | 常驻不重建（指标地址稳定） |
| `WalWriter` | `std::unique_ptr`（`SetWalStorage` 重建） | `SetWalStorage` | `Shutdown` 最后 Stop |
| `StateMachineHost` | `std::unique_ptr`（`SetStateMachine` 重建） | `SetStateMachine` | 依赖 `StateMachine` 必须比 server 活得久 |
| `SnapshotService` | `std::unique_ptr`（构造期创建） | ctor + `SetContext/SetMetrics/SetStore/SetHost/SetTransport` | 同上 |
| `WalStorage*` / `SnapshotFile*` / `HardState*` / `SnapshotStore*` | 借用 | 各自 setter | 必须比 server 活得久（C15-6 / R-TH-07） |
| `RaftTransport*` | 借用（存在 `RaftNode` 内 + `SnapshotService`） | `SetTransport` | 必须比 server 活得久（`replication_concurrency_test` 依赖 transport 晚析构） |
| `MetricsRegistry*` | 借用 | `SetMetrics` | registry 生命周期包住 server + HTTP（C15-9）；注册发生在 `latch_` 外（B1） |
| `SqlHandler` | `std::function` 值 | `SetSqlHandler` | 捕获的 service 必须比 server 活得久 |
| 6 个快照指标 / 2 个请求计数 | 值成员 | ctor / `SetMetrics` | 地址稳定（指标注册保存地址） |

`RaftNode` 侧另有 **15 个借用钩子**（`raft_node.h:55-113`）：`wal_storage`、`hard_state`、
`state_machine_host`、`wal_writer`、`snapshot_file`、`snapshot_store`、`snapshot_service`、
`install_snapshots_total`、`stopping`、`snapshot_send_latency`、`fill_append_entries`、
`lifecycle_latch`、`is_server_thread`、`mark_server_thread`、`raft_start_allowed`。
其中 5 个（`stopping` / `lifecycle_latch` / `is_server_thread` / `mark_server_thread` / `raft_start_allowed`）
指向 ReplicaServer 的生命周期字段与 thread_local 标记——**这是"ReplicaServer 仍是唯一装配者"的硬证据**，
Phase 5 不拆这些钩子（doc21 R-10 建议的 RaftNode 自包含化留 Phase 6）。

#### 1.2.6 缺口（Phase 5 要解决的 6 件事）

| # | 缺口 | 证据 | Phase 5 对应 |
|---|---|---|---|
| G1 | 无 `ReplicaConfig`，20 个 setter 手工顺序，构造后可能"漏 setter"半初始化 | `main.cpp` / `replicationd.cpp` 各自手写顺序 | §3 ReplicaConfig、§4 Builder |
| G2 | 无 `ReplicaBuilder`，`main.cpp` 430 行里装配 + 运行模式混杂 | `main.cpp:210-300`（装配）vs `:330-419`（运行） | §4、§7 |
| G3 | 无 `ReplicaApp`，依赖对象的声明顺序决定析构顺序（R-TH-07）；且 main 的 `MetricsRegistry metrics` 声明在 `server` 之后（`main.cpp:212` vs `:210`）→ 析构先于 server，**违反 C15-9 "registry 生命周期包住 server"** | `main.cpp:221-226` 的注释与 `shutdown_and_fail`；doc23 §0.7 | §5（App 拥有 registry 且声明顺序保证 registry 最后析构） |
| G4 | 两个入口（`bustub-replica` / `replicationd`）装配代码重复且顺序不同 | §1.2.3 两段对比 | §4 固化一份顺序；`replicationd` 保留（§1.3） |
| G5 | 无"构造后漏 setter"检测，错误配置到第一次写盘/恢复才暴露 | `config.cpp` 只解析、`startup.cpp` 校验不完整 | §3.4 校验表、§4.4 漏装配检测 |
| G6 | 无统一嵌入式/测试入口 | 24 个测试文件各自 `ReplicaServer + Set*` | §4.6、§8.1 embedded 测试 |

### 1.3 边界（in / out）

| 范围 | 内容 | 判定 |
|---|---|---|
| **IN** | `ReplicaConfig` 扩展 + 校验（`config.h/.cpp`、`startup.h/.cpp`） | Phase 5 S2 |
| **IN** | `ReplicaBuilder` / `ReplicaApp`（`src/bustub_replica/`，新增 4 文件） | Phase 5 S3/S4 |
| **IN** | `tools/bustub-replica/main.cpp` 收缩 + `options.{h,cpp}` | Phase 5 S5 |
| **IN** | 5 个新测试 + `startup_test` 扩写 + `ci.sh TARGETS` | Phase 5 S2–S6 |
| **IN** | 嵌入式/3 节点 e2e 脚本 `scripts/linux/verify_phase5.sh`（POSIX） | Phase 5 S6 |
| **IN** | 基线/验收脚本 `scripts/phase5/verify_phase5.py`、快照与日志归档 | Phase 5 S1/S7 |
| **IN（P0 前置）** | T09（R-SNAP-10 / R-INV-06 / R-INV-09 + T-03/04/05/15）、T14（R-INV-11..15 + T-09/T-10） | §1.4；独立提交 |
| **OUT** | Raft 算法/锁序/线程模型的新改造（除 P0 正确性修复） | Phase 6 |
| **OUT** | wire / disk 格式演进（含 SQL RPC 版本协商） | Phase 6+ |
| **OUT** | `ObjectStore` / `SnapshotBackend` 抽象 | Phase 6 |
| **OUT** | `replicationd` 迁移到 `ReplicaApp`（含 `--check-config`、idle、import-v1-snapshot、snapshot_interval 线程） | Phase 5.5/6；Phase 5 只保证其**编译与行为不变**。已知残留：其 9 处启动早退**不调用 `Shutdown()`**，依赖 `ReplicaServer` 析构兜底，而依赖对象声明在 server 之后（`replicationd.cpp:340-345`）→ R-TH-07 型 UAF 窗口仍在（doc23 §0.6）；Phase 5 **不修**，登记 Phase 6 |
| **OUT** | 删除/废弃/私有化 `ReplicaServer` 的 20 个 setter（61 API 冻结） | Phase 6 之后单独评估 |
| **OUT** | `RaftNode` 自包含化（析构 StopRaft、无锁访问器契约注释） | Phase 6（doc21 R-10） |
| **OUT** | 指标注销句柄（doc21 R-06 / R-TH-08） | Phase 6 |
| **OUT** | 进程信号处理 / 优雅 SIGTERM（`bustub-replica` 现状无信号处理） | Phase 6 |

### 1.4 T09 / T14 是否前置（结论 + 理由 + 排期）

**结论**：
- **T09：必须前置（P0，阻塞 Phase 5 的 S1 基线冻结）**。
- **T14：推荐前置（P0）；若 lead 决定不做，必须按 doc17 §6.7 书面豁免，并在 Phase 5 完成报告中把
  lease/ReadIndex 安全性列为"未覆盖"**。

**理由（逐条给证据）**：

1. doc20 §6 把 `R-T09-01/02/03` 标为 **P1 开放**且写明"Phase 5 前置"；doc21 §8.2 的 P1 must-fix 第 1 条再次要求
   "T09 正确性收口，或由 lead 正式登记 Phase 5 前置 + 目标批次"。两份独立文档口径一致，Phase 5 计划不能绕过。
2. T09 的三个缺陷都在 Phase 5 **会依赖的装配语义**上：
   - `R-SNAP-10`：`SnapshotService::TakeSnapshot`（`snapshot_service.cpp:23`）先读 `last_applied` 再 `SerializeToFile`，
     与 `RaftNode::ApplyCommitted`（`raft_node.cpp:387`，持 `apply_mutex_`）之间没有串行窗口；
     Phase 5 的 Builder 只负责把 `SetStateMachine`/`SetSnapshotStore` 挂好，**修不了**这个竞态。
   - `R-INV-06`：no-op / Propose 的 `wal_writer_->Append` 失败分支（`raft_node.cpp:1011-1023`、`:1180-1192`）
     只降级/返回失败，不回滚已 append 的内存 `log_`；Phase 5 的恢复路径（`RecoverFromWal`）在 Build 阶段调用，
     如果先做 Phase 5 再修，等于把"带缺陷的恢复语义"写进 App 的 Build 验收。
   - `R-INV-09`：`MajorityIndexLocked`（`raft_node.cpp:496-501`）self 进度用 `log_.LastIndex()` 而非 `persisted_index_`；
     单节点/自回包场景 commit 可能越过 WAL 持久点，Phase 5 的 start/stop 测试会放大该窗口。
3. T14 的 C1（lease 参数校验：`lease_duration + max_clock_drift + RTT < election_timeout`）与 Phase 5
   **配置校验天然同源**：如果不先修 T14，Phase 5 的 `ReplicaConfig` 校验要么漏掉 lease 安全性、
   要么在 config 层重复实现一套而 `RaftNode` setter 仍然不校验（`raft_node.cpp:153-170` 只赋值）。
   先做 T14 可以让"配置层只做声明式校验、Raft 层做准入断言"一次成形。
4. **文件不冲突，可以并行，但基线必须后置**：T09/T14 写 `snapshot_service.*`、`raft_node.*`、
   `tcp_transport.cpp`（构造期 `apply_guard` 接线）/ `tcp_transport.h`（注释）；Phase 5 主体写
   `config.*`、`startup.*`、新增 `bustub_replica/replica_{app,builder}.*`、`main.cpp`、`options.*`、测试。
   两者**没有同一 hunk**。因此排期上允许 P0 ∥ S1 的"准备"（写脚本/不冻结哈希），
   但 **S1 的基线哈希必须在 P0 全部完成并通过验收后拍**；P0 与 Phase 5 的提交/回滚单元必须分开。

**P0 的最小交付（引用 doc17 T09/T14 任务卡，不扩范围）**：

| 任务 | 写范围 | 最小验收 | 回滚点 |
|---|---|---|---|
| T09 | `snapshot_service.h/.cpp`（`SnapshotContext` 增 `apply_guard`）、`raft_node.h/.cpp`（`MajorityIndexLocked` 用 `persisted_index_`、WAL 失败 `log_.TruncateFrom`、`apply_guard` 访问器）、`tcp_transport.cpp`（ctor 接线，若需要）、`test/recovery/{snapshot_state,log_replication,durability,append_batch}.cpp` 或新增 `apply_exactly_once_test.cpp` | T-03 并发 Propose + 重启对账；T-04 非幂等计数器并发 apply；T-05 非幂等状态机 + 并发快照 100 次；T-15 单节点 + fake WalWriter 失败 → commit 不前进；`snapshot_state`/`chunked_snapshot`/`compaction`/`durability`/`crash_matrix` 全绿；TSan 0 | `artifacts/rollback/p5_p0_before/`（7 文件快照）+ `R5pre_after` 哈希 |
| T14 | `raft_node.cpp`（`Query` ack 判定 `reply.term == term` 且成功、多数派 predicate）、`raft_node.h`（lease setter 注释/返回）、`tcp_transport.cpp`（Facade setter 若需返回）、`tcp_transport.h`（注释）、`test/recovery/multi_node_test.cpp`（T-09/T-10） | T-09 非法 lease 配置被拒；T-10 伪造回包 term/success → `Query.success=false`；`multi_node` ×10、`election`/`prevote`/`partition` 全绿 | `artifacts/rollback/p5_p0_t09_after/` + `p5_p0_t14_after` 哈希；失败回 T09 完成树 |

**若 lead 豁免 T14**：Phase 5 的 `ReplicaConfig` 仍做**结构性校验**（`lease_duration_ms ≥ 1`、
`max_clock_drift_ms ≥ 0`），但**不实现** `L + drift + RTT < election_timeout` 的准入拒绝、不声称 ReadIndex/lease 安全；
在 doc22 §10.3（D1）与 doc17 §6.7 双登记，并在 Phase 5 完成报告（建议 doc24）§残余风险中保留 R-INV-11..15。

### 1.5 与 doc10 的偏差（先声明，避免"计划与历史方案不一致"的误读）

| # | doc10 原案（§5 Phase 5） | 本计划 | 理由 |
|---|---|---|---|
| 1 | 新增 `src/include/replication/replica_config.h` | **不新建**，扩展 `src/include/replication/config.h` 的 `ReplicaConfig` | 同名结构已存在（`config.h:26`，被 `config.cpp`/`startup.cpp`/`replicationd`/`metrics_test`/`startup_test` 使用），新建会 ODR/双源；扩展可保留 `replicationd` 全部 key |
| 2 | `ReplicaBuilder/ReplicaApp` 放 `src/replication/` | 放 `src/bustub_replica/` | 依赖方向：`bustub_replica → replication`（6 处），反向 0 处；放 replication 会制造循环层依赖；App 需要 `SqlCommandStateMachine/SqlReplicaService`（上层） |
| 3 | `ReplicaServer` 内部改为 `std::unique_ptr<ReplicaApp> app_`（§3.4） | Phase 5 **不反转** `ReplicaServer`：App 拥有 `ReplicaServer`（组合而非替换） | 反转会让 61 API 全部变成转发层、24 个测试文件 + 2 工具同时受影响，风险与收益不成比例；App 拥有 Server 同样满足"main 只做参数/启动"，且 Server 零改动 |
| 4 | Phase 5 同时收口 `ReplicaConfig` / Builder / App（2–3 天） | 拆成 P0 + 7 小步，估 7.5–9.5 人日 | 现状比 doc10 写作时多了 Phase 4 的 61 API 冻结、T09/T14 前置、Node 生命周期契约（C15-6），必须按可回滚小步执行 |
| 5 | 不涉及 `replicationd` | Phase 5 明确 **不迁移** `replicationd`（只保证其编译/行为不变） | 它的配置/快照/v1/`--check-config` 语义与 bustub-replica 不同；双工具同时迁移无法二分回滚 |

---

## 2. 具体文件清单（新增 / 修改 / 不改）

### 2.1 新增文件（13 个文件：2 头 + 2 cpp + options 2 + 测试 5 + 脚本 2）+ 证据目录

| # | 路径 | 类型 | 预估行数 | 职责 | 所属步骤 |
|---|---|---|---|---|---|
| N1 | `src/include/bustub_replica/replica_app.h` | 头 | ~130 | `ReplicaApp`（composition root：拥有哪些组件、状态机、Start/Stop/Run 接口、只读访问器）、`ReplicaAppState`、`ReplicaRunOptions` | S4 |
| N2 | `src/bustub_replica/replica_app.cpp` | cpp | ~330 | `ReplicaApp` 生命周期实现、`ServerSqlConsensus` 适配器（从 `main.cpp:113-132` 移入）、`Run()` 三模式、事务监控线程 | S4 |
| N3 | `src/include/bustub_replica/replica_builder.h` | 头 | ~110 | `ReplicaBuilder` 流式 API + `Build()`；`ReplicaBuildOptions`（可选项） | S3 |
| N4 | `src/bustub_replica/replica_builder.cpp` | cpp | ~380 | 14 阶段装配顺序、漏装配检测、错误模型、`Build()` → `unique_ptr<ReplicaApp>` | S3 |
| N5 | `tools/bustub-replica/options.h` | 头 | ~70 | CLI `Options` 结构、解析函数声明、默认路径推导声明 | S5 |
| N6 | `tools/bustub-replica/options.cpp` | cpp | ~230 | 15 个现有 flag 的解析（保持逐字语义）、`Options → ReplicaConfig` 映射、默认路径、`--check-config` | S5 |
| N7 | `test/replica/replica_config_test.cpp` | 测试 | ~200 | 默认值 / mode / 新 key 解析 / 校验规则 / 目录探测（§8.1） | S2 |
| N8 | `test/replica/replica_builder_test.cpp` | 测试 | ~220 | Build 成功/失败、无网络副作用、漏装配检测、单次 Build（§8.1） | S3 |
| N9 | `test/replica/replica_app_test.cpp` | 测试 | ~260 | Start/Stop/幂等/失败回滚/metrics/HTTP/Run 退出码（§8.1） | S4 |
| N10 | `test/replica/replica_app_no_setter_after_start_test.cpp` | 测试 | ~160 | App 无配置 setter（编译期 trait）、Builder 单次、config 冻结、legacy setter-after-start 告警保留（§8.1） | S4 |
| N11 | `test/replica/replica_app_embedded_test.cpp` | 测试 | ~220 | 嵌入式 3 节点、Kv/Log 状态机、重启恢复、快照、无 BusTub 依赖（§8.1） | S6 |
| N12 | `scripts/linux/verify_phase5.sh` | 脚本 | ~150 | POSIX e2e：3 节点 `bustub-replica` + `bustub-sql-client` + metrics + 重启（§8.4） | S6 |
| N13 | `scripts/phase5/verify_phase5.py` | 脚本 | ~150 | 静态门禁：61 API 快照 / 单一定义 / main 行数 / CLI flag 集 / 禁止修改清单 / 新文件存在（§8.3/§8.4） | S1 |
| N14 | `artifacts/ci/p5_s1_baseline/**` | 证据 | — | P0 后 4 核心文件 + config/startup + public API 快照 + CLI flag 列表 + SHA256 | S1 |
| N15 | `artifacts/ci/p5_s*/**`、`artifacts/rollback/p5_*` | 证据 | — | 每步 before/after 快照、日志、SUMMARY（不清理） | S1–S7 |

> 命名说明：测试文件名按 `test/*/*test.cpp` 的 GLOB 规则自动成为 target；`replica_app_no_setter_after_start_test`
> 较长但可读，且能直接对上本次验收项。

### 2.2 修改文件（10 个源码/脚本 + 3 个文档）

| # | 路径 | 改动 | 预估 | 是否触碰 61 API | 所属步骤 |
|---|---|---|---|---|---|
| M1 | `src/include/replication/config.h` | `ReplicaConfig` 增加 13 个字段（§3.2）；注释声明"单一配置源" | 51 → ~115 行 | 否（不是 ReplicaServer） | S2 |
| M2 | `src/replication/config.cpp` | `LoadFromFile` 增加新 key 解析（bool/列表/字符串）；unknown key 仍报错 | 122 → ~210 行 | 否 | S2 |
| M3 | `src/include/replication/startup.h` | 增加 `ValidateForDaemon` / `ValidateForApp` 的必要声明（若拆两档；默认沿用 `ValidateConfig` + 注释） | 45 → ~60 行 | 否 | S2 |
| M4 | `src/replication/startup.cpp` | `ValidateConfig` 扩校验（§3.4）；新增 `ProbeTcpPortBindable` 之外的纯检查（bind 地址/lease/SQL 路径/peer_hosts/object_store_uri） | 161 → ~260 行 | 否 | S2 |
| M5 | `src/bustub_replica/CMakeLists.txt` | `add_library` 源列表加 `replica_app.cpp`、`replica_builder.cpp` | +2 行 | 否 | S3/S4 |
| M6 | `tools/bustub-replica/CMakeLists.txt` | `set(SQL_REPLICA_SOURCES main.cpp options.cpp)` | +1 行 | 否 | S5 |
| M7 | `tools/bustub-replica/main.cpp` | 430 → ≤120 行（§7） | 430 → ~110 行 | 否（不 include tcp_transport.h 后更干净） | S5 |
| M8 | `test/recovery/startup_test.cpp` | 增加新字段/新规则用例（与 N7 分工：N7 测 config，M8 测既有 daemon 校验不回退） | 107 → ~190 行 | 否 | S2 |
| M9 | `scripts/linux/ci.sh` | `TARGETS` 38 → 45（+5 新 + `log_recovery_test` + `s4_lifecycle_regression_test`）；不新增阶段 | +1 行（数组） | 否 | S1/S2–S6 逐步追加 |
| M10 | `scripts/linux/check_layers.sh` | 新增第 3 条检查：`src/replication` / `src/include/replication` 不得 include `bustub_replica/*`（防反向层依赖） | +12 行 | 否 | S3 |
| M11 | `docs/整合/00_总纲.md` | §1 登记 docs 21–23（Phase 5 计划/完成报告） | +2 行 | 否 | S7 |
| M12 | `docs/整合/11_Phase1-6检查与剩余问题.md` | Phase 5 状态回填（完成后） | 回填段落 | 否 | S7 |
| M13 | `docs/整合/24_Phase5完成报告.md` | 新增完成报告（S7 产出；**建议编号 24**——doc23 已被并行`Phase5现状盘点`占用；本文只预留编号） | 新文档 | 否 | S7 |

### 2.3 明确"不修改"（Phase 5 主体的硬边界）

| 对象 | 文件 | 依据 |
|---|---|---|
| 61 API / 65 条公有声明 | `src/include/replication/tcp_transport.h` **不改** | doc20 §3.3 / doc21 §2.2；S1 抓快照，`verify_phase5.py` 逐步比对 |
| Facade 实现 / wire 编解码 / 消息帧 | `src/replication/tcp_transport.cpp` **不改**（P0 除外；T09 可能改构造期 wiring） | wire 39 个 `Encode*/Decode*`、`kMagic=0x314C5242`、wire `kProtocolVersion=3`（`tcp_transport.cpp:285-286`） |
| Raft 算法/状态/锁 | `src/include/replication/raft_node.h`、`src/replication/raft_node.cpp` **不改**（P0 除外） | doc15 C15-1/2/4/5；doc20 §3.1/3.2 |
| 快照服务 | `src/include/replication/snapshot_service.h`、`src/replication/snapshot_service.cpp` **不改**（P0/T09 除外） | R-SNAP-01/03/04 契约；doc21 §5.1 逐字节基线 |
| disk 格式 | `wal_*`、`hard_state.*`、`snapshot_store.*`、`snapshot_file.*`、`wal_record.*`、`state_machine_host.*` | doc21 §5.1：与 R3_after 逐字节一致 |
| 消息结构 | `raft_messages.h`、`client_messages.h` | doc21 §5.1 |
| 根构建 | `CMakeLists.txt`（根）、`test/CMakeLists.txt`（GLOB 自动） | 只改对象库/工具/测试源的**子目录** CMake；根不动 |
| 第二工具 | `tools/replicationd/replicationd.cpp` | §1.3 OUT；只要求扩字段后仍编译且行为不变 |
| `version.h` 语义版本 | `kReplicationVersion` 是否 0.4.0 → 0.5.0 由 lead 决策（§10.3 D5）；wire 常量冻结 | 附录 B 复现 |

### 2.4 依赖方向（目标，S3 后由 `check_layers.sh` 第 3 条守护）

```text
tools/bustub-replica/main.cpp + options.{h,cpp}        （工具层，只做 CLI → config）
        │
        ▼
src/bustub_replica/replica_builder.{h,cpp}             （组合根：所有权 + 构造顺序）
src/bustub_replica/replica_app.{h,cpp}                 （组合根：生命周期 + Run）
        ├─ src/bustub_replica/{sql_state_machine, sql_replica_service, storage_engine}
        │        └─ 只向 replication 层 include（现有 6 处，方向不变）
        ▼
src/replication/{replica 组件：tcp_transport / raft_node / snapshot_service / wal_* / hard_state / ...}
        （下层不 include 任何 bustub_replica/*；新增 check_layers 规则守护）
```

### 2.5 构建系统影响

1. `src/replication/CMakeLists.txt` **不改**；`src/bustub_replica/CMakeLists.txt` 加 2 个 cpp（M5）。
2. `test/CMakeLists.txt` **不改**，但它是 `file(GLOB_RECURSE ... test/*/*test.cpp)`（`test/CMakeLists.txt:5`）：
   新增测试文件后**必须重新 configure**，否则 `build-tests`/`build-linux` 不会生成新 target（doc21 §6.2 已记录
   `s4_lifecycle_regression_test` 因未 reconfigure 在 Windows 缺失的同类问题）。
3. `ci.sh` 的 `TARGETS` 是显式数组（`scripts/linux/ci.sh:30`），新 target 不加入不会跑；S1 先补 2 个既有缺口，
   S2–S6 每步追加 1–2 个新 target。
4. Windows：`build/` 是共享资源，新增文件 + GLOB 需要重新 configure；S7 统一做一次重建并复跑
   （与 Phase 4 的 T18 相同纪律：0 error/0 warning、源码零漂移）。

---

## 3. ReplicaConfig（字段 / 默认值 / 校验 / 来源）

### 3.1 落点与命名冲突（先解决再写代码）

**事实**：`src/include/replication/config.h:26` 已定义 `struct ReplicaConfig`（`replicationd` 的 key=value 配置），
`config.cpp:57` 实现 `LoadFromFile`，`startup.cpp:75` 用它做 `ValidateConfig`；使用者包括
`tools/replicationd/replicationd.cpp`（`ReplicaConfig config;`）、`test/recovery/startup_test.cpp:29`、
`test/recovery/metrics_test.cpp:114-130`。

**决策**：Phase 5 **扩展**该结构，不新建 `replica_config.h`。理由：避免同名结构/双配置源；
现有 key 全部保留；`metrics_test.ConfigParsesKnownKeysAndRejectsUnknown` 的"未知 key 必须报错"语义不变；
`replicationd --check-config` 继续用同一入口校验。

### 3.2 目标结构（S2 完成后的 `config.h`，示意）

```cpp
struct ReplicaConfig {
  // ── 身份 / 网络 ────────────────────────────────────────────────
  int node_id{-1};
  int port{0};
  std::vector<int> peers;                    // peers[id] = port；空 = 单节点 {port}
  std::vector<std::string> peer_hosts;       // 与 peers 同下标；空项 = 127.0.0.1（Phase 5 新增）
  std::string bind_address{"127.0.0.1"};      // 入站 bind（Phase 5 新增）
  std::string auth_token;                    // 双端共享密钥（Phase 5 新增）
  int max_connections{128};                  // 背压上限（Phase 5 新增）
  bool fault_injection_enabled{false};       // 远程 SetPeerFaults 准入（Phase 5 新增）

  // ── 持久化路径 ────────────────────────────────────────────────
  std::string wal_path;                      // 单文件 WAL（data_dir 为空时使用）
  std::string data_dir;                      // 分段 WAL 目录；非空优先于 wal_path
  int wal_segment_bytes{64 * 1024 * 1024};
  std::string hard_state_path;
  std::string snapshot_path;                 // v1 单文件快照
  std::string snapshot_dir;                  // v2 世代快照目录
  std::string archive_dir;                   // WAL 归档（Phase 5 新增）
  std::string db_path;                       // SQL 状态机 BusTub 路径（Phase 5 新增）

  // ── 状态机 / 快照节流 ─────────────────────────────────────────
  std::string state_machine{"log"};          // log | kv | sql（旧默认保持 log，见 §3.6）
  int snapshot_interval_ms{0};
  int snapshot_chunk_budget{8};              // Phase 5 新增

  // ── 时序 / lease ──────────────────────────────────────────────
  int election_timeout_ms{300};
  int heartbeat_ms{50};
  bool lease_read{false};                    // Phase 5 新增
  int lease_duration_ms{150};                // Phase 5 新增
  int max_clock_drift_ms{20};                // Phase 5 新增

  // ── 观测 ──────────────────────────────────────────────────────
  int metrics_port{0};
  std::string metrics_bind{"127.0.0.1"};     // Phase 5 新增

  // ── Phase 6 预留：Phase 5 非空即拒绝，禁止静默忽略 ────────────
  std::string object_store_uri;

  auto LoadFromFile(const std::string &path, std::string *error) -> bool;
};
```

### 3.3 字段表（27 个字段）

> 来源缩写：CLI=命令行 flag；CFG=`--config` key=value；TOOL=工具默认（`options.cpp`/`replicationd`）；
> DERIVED=构建前推导；P6=Phase 6 预留。

| # | 字段 | 类型 | 默认值 | 校验规则（错误 = Build/--check-config 失败） | 来源 / 使用者 |
|---|---|---|---|---|---|
| 1 | `node_id` | int | `-1` | 必须 `>= 0`；`peers` 非空时必须 `< peers.size()` | CLI `--id` / CFG `node_id`；Builder/Server ctor |
| 2 | `port` | int | `0` | `1..65535`；不能被 `peers[node_id]` 之外的值覆盖（见 #3） | CLI `--port` / CFG `port`；Server ctor |
| 3 | `peers` | vector<int> | 空 | 空 = 单节点 `{port}`（DERIVED）；非空时每项 `1..65535`、无重复、`peers[node_id]` 为 0 时用 `port` 补齐（警告：与 `port` 不一致会被覆盖） | CLI `--peers 28000,28001,28002` / CFG `peers=0:28000,...` |
| 4 | `peer_hosts` | vector<string> | 空 | 非空时 `size <= peers.size()`；每项非空；用于 `TcpTransport::SetPeerAddress` | P5 新增；CLI `--peer-hosts`（可选）/ 嵌入式 |
| 5 | `bind_address` | string | `"127.0.0.1"` | 非空；`"0.0.0.0"` 或合法 IPv4（`inet_pton`，Builder 校验；避免 Start 后才失败） | CLI `--bind` / CFG `bind_address`；`SetBindAddress` |
| 6 | `auth_token` | string | `""` | 任意；非空时**必须**同时设置到 `TcpTransport` 与 `ReplicaServer`（Builder 保证） | CLI `--auth-token` / CFG `auth_token`；双端 |
| 7 | `max_connections` | int | `128` | `>= 1` | P5 新增；CLI `--max-connections`（可选）；`SetMaxConnections` |
| 8 | `fault_injection_enabled` | bool | `false` | 无；true 时记录 warning（演示/测试用途） | CLI `--allow-fault-rpc`；`SetFaultInjectionEnabled` |
| 9 | `db_path` | string | `""` | `state_machine == "sql"` 时必填；父目录可写；空目录表示内存/测试模式（非 SQL） | CLI `--db` / TOOL 默认 `artifacts/sql-replica/node<id>/bustub.db`；`SqlCommandStateMachine` |
| 10 | `data_dir` | string | `""` | 目录可写；非空时优先于 `wal_path`（同时设置时 warning） | CLI `--raft-data` / `--data-dir` / CFG `data_dir`；`WalLog` |
| 11 | `wal_path` | string | `""` | `data_dir` 为空时使用；父目录可写；两者都空 = 内存模式（warning） | CLI `--wal` / CFG `wal`；`WalFile` |
| 12 | `wal_segment_bytes` | int | `64 MiB` | `> 0`；目录剩余空间 `< 2 * segment` 时 warning | CFG `wal_segment_bytes`；`WalLog::SetSegmentLimits` |
| 13 | `hard_state_path` | string | `""` | 父目录可写；空 = 不持久化 term/vote（测试语义保持） | CLI `--hard-state` / CFG `hard_state`；`HardState` |
| 14 | `snapshot_path` | string | `""` | 父目录可写；v1 单文件快照（回滚/迁移路径） | CLI `--snapshot` / CFG `snapshot`；`SnapshotFile` |
| 15 | `snapshot_dir` | string | `""` | 目录可写；与状态机同时挂上才启用 v2 快照 | CLI `--snapshot-dir` / CFG `snapshot_dir`；`SnapshotStore` |
| 16 | `archive_dir` | string | `""` | 目录可写；空 = 不归档 | CLI `--archive-dir`；`WalLog::SetArchiveDir` |
| 17 | `snapshot_interval_ms` | int | `0` | `>= 0`；`> 0` 时必须 `snapshot_dir` 非空 | CFG `snapshot_interval_ms`（replicationd 用；bustub-replica Phase 5 不启用） |
| 18 | `state_machine` | string | `"log"` | `log` / `kv` / `sql`；**默认值保持 `"log"` 以兼容 replicationd**；bustub-replica 的 `options.cpp` 显式置 `"sql"`（§3.6） | CFG `state_machine` / TOOL；Builder 工厂 |
| 19 | `snapshot_chunk_budget` | int | `8` | `>= 1` | P5 新增；CLI `--snapshot-chunk-budget`（可选）；`SetSnapshotChunkBudget` |
| 20 | `election_timeout_ms` | int | `300` | `> 0`；`< 2 * heartbeat_ms` 时 warning（保持现有 warning，不升级为 error） | CLI `--election-timeout` / CFG；`SetElectionTimeoutMs` |
| 21 | `heartbeat_ms` | int | `50` | `> 0` | CLI `--heartbeat` / CFG；`SetHeartbeatMs` |
| 22 | `lease_read` | bool | `false` | true 时须满足 T14 规则（若 T14 未做：Phase 5 只做结构性校验，见 §1.4） | CLI `--lease-read` / CFG；`SetLeaseReadEnabled` |
| 23 | `lease_duration_ms` | int | `150` | `>= 1`；`lease_read=true` 时 `lease_duration + max_clock_drift + 20 < election_timeout`（error） | CLI `--lease-duration-ms`；`SetLeaseDurationMs` |
| 24 | `max_clock_drift_ms` | int | `20` | `>= 0`；同上 | CLI `--max-clock-drift-ms`；`SetMaxClockDriftMs` |
| 25 | `metrics_port` | int | `0` | `0` 或 `1..65535`；非 0 时不能等于 `port`（监控不共享数据端口） | CLI `--metrics-port` / CFG；`HttpServer` |
| 26 | `metrics_bind` | string | `"127.0.0.1"` | 非空；HTTP bind 地址 | CLI `--metrics-bind`（replicationd 已有）/ CFG |
| 27 | `object_store_uri` | string | `""` | **非空即 error**：`"object_store_uri is reserved for Phase 6"` | P6；禁止静默忽略 |

### 3.4 校验规则汇总（实现位置：`startup.cpp::ValidateConfig` + Builder 补充）

| 级别 | 规则 | 现有/新增 | 备注 |
|---|---|---|---|
| error | `node_id >= 0`、`port 1..65535`、`metrics_port 0..65535`、`metrics_port != port` | 现有 | `startup.cpp:78-89` |
| error | `peers` 每项合法、无重复、`node_id` 在范围内、`peers[node_id]` 与 `port` 不一致仅 warning | 现有 | `startup.cpp:104-122` |
| error | `data_dir` / `snapshot_dir` / `snapshot_path` 父目录 / `hard_state_path` 父目录可写探测（会建目录） | 现有 | `startup.cpp:30-35,124-145` |
| error | `state_machine` ∈ {log,kv}（Phase 5 扩为 {log,kv,sql}） | 扩 | 现有 `startup.cpp:90-92` |
| error | `snapshot_interval_ms > 0` 需 `snapshot_dir` | 现有 | `startup.cpp:93-95` |
| error | `wal_segment_bytes > 0` | 现有 | `startup.cpp:96-98` |
| warning | `election_timeout_ms < 2 * heartbeat_ms` | 现有 | `startup.cpp:99-102`；保持 warning 不改行为 |
| error（新） | `bind_address` 非空且为 `0.0.0.0`/合法 IPv4 | 新 | Builder 校验（`inet_pton`，平台封装） |
| error（新） | `max_connections >= 1`、`snapshot_chunk_budget >= 1` | 新 | |
| error（新） | `peer_hosts.size() <= peers.size()` 且项非空 | 新 | |
| error（新） | `db_path` 非空时父目录可写；`state_machine == "sql"` 时必须非空 | 新 | SQL 模式专属 |
| error（新） | `lease_read=true` 时 `lease_duration_ms>=1`、`max_clock_drift_ms>=0`、`lease+drift+20 < election_timeout`（T14 前置后升级为 error；未前置时只做前两个结构性检查） | 新 | §1.4 |
| error（新） | `object_store_uri` 非空 → 明确失败 | 新 | Phase 6 预留 |
| error（新） | `archive_dir` 可写 | 新 | |
| warning（新） | `data_dir` 与 `wal_path` 同时设置（前者优先）；`auth_token` 为空但 `peers.size()>1` | 新 | 不阻塞 |
| warning（新） | `fault_injection_enabled=true` | 新 | 演示用途提示 |

校验执行点：`--check-config`（工具层）与 `ReplicaBuilder::Build()` 都调用同一个 `ValidateConfig`；
Build 在**任何组件构造之前**失败（fail-fast），并在错误串前缀 `stage=validate:` 便于排障。

### 3.5 来源与优先级

| 优先级 | 来源 | 说明 |
|---|---|---|
| 1 | CLI | `tools/bustub-replica/options.cpp` / `replicationd` 解析；覆盖配置文件 |
| 2 | `--config` 文件 | 仅 `replicationd` 使用 `LoadFromFile`；bustub-replica Phase 5 **不加** `--config`（避免扩大范围，可作 Phase 6） |
| 3 | 工具默认值 | `options.cpp` 推导默认路径（`artifacts/sql-replica/node<id>/...`）与 `state_machine="sql"`；**库层 Builder 不做隐式路径默认** |
| 4 | 结构体默认值 | §3.3 的默认列；`replicationd` 的旧默认不动 |
| 5 | 派生 | `peers` 空 → `{port}`；`peers[node_id]==0` → `port` |

### 3.6 兼容性（S2 验收口径）

1. **旧 key 全部可用**：`node_id/port/peers/wal/data_dir/wal_segment_bytes/hard_state/snapshot/snapshot_dir/
   state_machine/snapshot_interval_ms/metrics_port/election_timeout_ms/heartbeat_ms`（`config.cpp:57-118`）语义不变。
2. **新 key 追加**：`peer_hosts, bind_address, auth_token, max_connections, fault_injection,
   archive_dir, db, snapshot_chunk_budget, lease_read, lease_duration_ms, max_clock_drift_ms,
   metrics_bind, object_store_uri`；bool 接受 `0/1/true/false`；列表用逗号分隔。
3. **未知 key 仍报错**（`metrics_test.cpp:124-131` 依赖 `"unknown config key"` 文案，保持）。
4. **`state_machine` 默认仍是 `"log"`**：`replicationd` 无行为变化；`bustub-replica` 的 `options.cpp`
   （工具层）显式设置 `config.state_machine = "sql"`，因此不需要改 `config.h` 默认值。
5. **结构体只增字段、不改顺序**：避免 `ReplicaConfig config;` 现有用法受影响（全仓无聚合初始化，
   附录 B 可复现）；`startup_test.cpp:29` 的 `ReplicaConfig config;` 方式不变。

---

## 4. ReplicaBuilder（API 与构建顺序）

### 4.1 API 草图（`replica_builder.h`，S3 落地）

```cpp
namespace bustub::replica {

/** Build 失败时的分类，便于测试断言/日志（不抛异常）。 */
enum class BuildError {
  kConfigInvalid,
  kStateMachine,
  kWal,
  kSnapshot,
  kHardState,
  kTransport,
  kServer,
  kRecovery,
  kSqlService,
  kHttp,
  kAlreadyBuilt,
};

struct ReplicaBuildOptions {
  bool enable_sql{true};        // state_machine=="sql" 时构造 SqlReplicaService
  bool enable_http{true};       // metrics_port > 0 且 enable_http
  bool enable_txn_monitor{true};// SQL 模式下的切主事务清理线程
};

class ReplicaApp;

class ReplicaBuilder {
 public:
  explicit ReplicaBuilder(replication::ReplicaConfig config);

  // —— 流式配置：只改 config 字段，不触发 IO；Build 才校验/构造 ——
  auto WithId(int id) -> ReplicaBuilder &;
  auto WithPort(int port) -> ReplicaBuilder &;
  auto WithPeers(std::vector<int> ports) -> ReplicaBuilder &;
  auto WithPeerHosts(std::vector<std::string> hosts) -> ReplicaBuilder &;
  auto WithBindAddress(std::string address) -> ReplicaBuilder &;
  auto WithAuthToken(std::string token) -> ReplicaBuilder &;
  auto WithMaxConnections(int max_connections) -> ReplicaBuilder &;
  auto WithPersistence(std::string data_dir, std::string hard_state_path) -> ReplicaBuilder &;
  auto WithWalFile(std::string wal_path) -> ReplicaBuilder &;
  auto WithSnapshot(std::string snapshot_dir, std::string snapshot_path = {},
                    std::string archive_dir = {}) -> ReplicaBuilder &;
  auto WithDatabase(std::string db_path) -> ReplicaBuilder &;
  auto WithStateMachineKind(std::string kind) -> ReplicaBuilder &;
  /** 嵌入式/测试：覆盖状态机工厂（log/kv 之外的自定义实现；所有权移交 App）。 */
  auto WithStateMachine(std::unique_ptr<replication::StateMachine> state_machine) -> ReplicaBuilder &;
  auto WithMetrics(int port, std::string bind_address = "127.0.0.1") -> ReplicaBuilder &;
  auto WithTimings(int heartbeat_ms, int election_timeout_ms) -> ReplicaBuilder &;
  auto WithLeaseRead(bool enabled, int lease_duration_ms = 150, int max_clock_drift_ms = 20)
      -> ReplicaBuilder &;
  auto WithFaultInjection(bool enabled) -> ReplicaBuilder &;
  auto WithSnapshotChunkBudget(int chunks) -> ReplicaBuilder &;
  auto WithOptions(ReplicaBuildOptions options) -> ReplicaBuilder &;

  /** 只读配置视图（Build 之前可改；Build 之后只读拷贝）。 */
  auto Config() -> replication::ReplicaConfig &;
  auto Config() const -> const replication::ReplicaConfig &;

  /** 纯校验：不构造组件、不建 socket；会创建/探测目录（与 ValidateConfig 一致）。 */
  auto Validate(std::string *error) -> bool;

  /** 唯一构造入口；成功后 Builder 进入 one-shot 终态（重复 Build 返回 kAlreadyBuilt）。 */
  auto Build(std::string *error) -> std::unique_ptr<ReplicaApp>;

 private:
  replication::ReplicaConfig config_;
  std::unique_ptr<replication::StateMachine> state_machine_override_;
  ReplicaBuildOptions options_;
  bool built_{false};
};

}  // namespace bustub::replica
```

### 4.2 各 With* 与 config 字段的映射

| Builder 方法 | 写入字段 | 是否影响装配顺序 |
|---|---|---|
| `WithId/WithPort/WithPeers/WithPeerHosts` | `node_id/port/peers/peer_hosts` | 影响网络/端口/进度的初始化 |
| `WithBindAddress/WithAuthToken/WithMaxConnections/WithFaultInjection` | 同名字段 | 必须在 `Start()` 前生效（Builder 内固定在阶段 B7） |
| `WithPersistence/WithWalFile/WithSnapshot/WithDatabase` | `data_dir/wal_path/hard_state_path/snapshot_dir/snapshot_path/archive_dir/db_path` | 决定持久化组件与恢复顺序 |
| `WithStateMachineKind/WithStateMachine` | `state_machine` / 覆盖工厂 | 决定状态机创建与 `SetStateMachine` 时机 |
| `WithMetrics` | `metrics_port/metrics_bind` | 决定 HTTP 对象与 `SetMetrics` 时机 |
| `WithTimings/WithLeaseRead` | `heartbeat_ms/election_timeout_ms/lease_*` | 必须在 `StartRaft()` 前 |
| `WithSnapshotChunkBudget` | `snapshot_chunk_budget` | 任意（构造期设置即可） |
| `WithOptions` | 不写 config | 控制 SQL/HTTP/事务监控是否启用 |

### 4.3 Build 顺序（14 个阶段，顺序即不变量）

| 阶段 | 动作 | 失败返回 | 必须在...之前 | 证据/理由 |
|---|---|---|---|---|
| B0 | 拷贝/规范化 config（`peers` 空→`{port}`；`peers[node_id]==0`→`port`） | `kConfigInvalid` | 全部 | `main.cpp:171-181` 的现有语义 |
| B1 | `ValidateConfig` + Builder 补充校验（§3.4） | `kConfigInvalid` | 全部 | fail-fast；`--check-config` 同源 |
| B2 | `metrics_ = make_unique<MetricsRegistry>()` | — | B8/B9 | App 拥有 registry（§5.4） |
| B3 | 创建状态机：覆盖工厂 > `sql`→`SqlCommandStateMachine(db_path, node_id)` > `log`/`kv` | `kStateMachine` | B7-`SetStateMachine` | `main.cpp:211`；`replicationd.cpp:356-364` |
| B4 | 持久化组件：`WalLog`（`Open` + `SetSegmentLimits` + 可选 `SetArchiveDir`）或 `WalFile`（`Open`）；`SnapshotStore`（`CleanupBroken`）；`SnapshotFile`；`HardState`（`Load`） | `kWal/kSnapshot/kHardState` | B7-恢复 | `main.cpp:247-275`；`replicationd.cpp:348-411`（"状态机+快照先挂，先挂持久化再恢复"） |
| B5 | `TcpTransport(peers)` + `SetAuthToken` + 按下标 `SetPeerAddress`；`FaultyRaftTransport(&tcp, peers.size())` | `kTransport` | B7-`SetTransport` | `main.cpp:234-241`；`tcp_transport.h:541-597` |
| B6 | `server_ = make_unique<ReplicaServer>(node_id, port)` | `kServer` | B7 | `main.cpp:210`；构造只装配 |
| B7 | **固定 setter 序列**（见下方 B7-1…B7-19） | 各阶段 | — | 对照 §1.2.3 A7–A11 + C15-8 |
| B8 | SQL 模块（仅 `state_machine=="sql"` 且 `enable_sql`）：`ServerSqlConsensus` → `SqlReplicaService` → `RegisterMetrics` → `sql_fenced`/`sql_apply_lag` gauge → `server_->SetSqlHandler(...)` | `kSqlService` | B9/Start | `main.cpp:213-219,242-245` |
| B9 | HTTP 对象（`metrics_port>0` 且 `enable_http`）：`HttpServer(metrics_port)` + `/metrics` `/healthz` `/readyz` 路由 + `SetBindAddress(metrics_bind)`（**不 Start**） | `kHttp` | Start | `main.cpp:284-299`；C15-9：HTTP 先于 server 停、registry 包住 server |
| B10 | `app_ = unique_ptr<ReplicaApp>(new ReplicaApp(parts))`；状态 `kBuilt`；**B10 结束时不得有 accept/worker/raft/HTTP 线程，也不得 bind 数据端口** | — | Start | §5.2；Builder 测试断言 |

B7 固定 setter 序列（每步在 Builder 内记录标志，B10 构造 App 前复核"漏装配"）：

| 步骤 | 调用 | 说明/约束 |
|---|---|---|
| B7-1 | `SetBindAddress(bind_address)` | 必须在 `Start()` 前 |
| B7-2 | `SetMaxConnections(max_connections)` | 运行期也允许（Phase 5 保留） |
| B7-3 | `SetAuthToken(auth_token)` | 与 B5 的 `transport.SetAuthToken` 成对 |
| B7-4 | `SetFaultInjectionEnabled(fault_injection_enabled)` | |
| B7-5..7 | `SetLeaseReadEnabled` / `SetLeaseDurationMs` / `SetMaxClockDriftMs` | 必须在 `StartRaft()` 前 |
| B7-8 | `SetStateMachine(state_machine.get())` | 必须在恢复前；重建 `StateMachineHost` |
| B7-9 | `SetSnapshotStore(snapshot_store.get())` | 必须在恢复前 |
| B7-10 | `SetSnapshotFile(snapshot_file.get())` | 仅 `snapshot_path` 非空 |
| B7-11 | `SetWalStorage(wal_storage.get())` | 创建 `WalWriter`；必须在恢复前 |
| B7-12 | `SetHardState(hard_state.get())` | 仅 `hard_state_path` 非空 |
| B7-13 | `RecoverFromWal(&error)` | 仅 WAL 配置非空；会启动 WalWriter IO 线程（**Build 的已知副作用**，§4.5） |
| B7-14 | `LoadHardState(&error)` | 仅 hard state 非空 |
| B7-15 | `SetClusterPorts(peers)` | 重置 per-peer 进度/lease/deadline（`raft_node.cpp` 注释） |
| B7-16 | `SetTransport(faulty_transport_.get())` | 与 `snapshot_service_->SetTransport` 同步（Facade 实现） |
| B7-17 | `SetHeartbeatMs` / `SetElectionTimeoutMs` | 必须在 `StartRaft()` 前 |
| B7-18 | `SetSnapshotChunkBudget(snapshot_chunk_budget)` | |
| B7-19（SQL） | 由 B8 调 `SetSqlHandler` | 必须在 `Start()` 前 |

### 4.4 漏装配检测（"构造后漏 setter"的防线）

Builder 内部维护 `AssembledParts` 位图（`state_machine / snapshot_store / snapshot_file / wal_storage /
hard_state / cluster_ports / transport / timings / metrics`），并在 B10 之前逐项断言：

| 条件 | 必须已装配 | 缺失时 |
|---|---|---|
| `state_machine != ""` 且组件创建成功 | `state_machine` | `kStateMachine` |
| `snapshot_interval_ms > 0` 或 `snapshot_dir` 非空 | `snapshot_store` | `kSnapshot` |
| `snapshot_path` 非空 | `snapshot_file` | `kSnapshot` |
| `data_dir`/`wal_path` 非空 | `wal_storage` + 恢复已执行 | `kWal`/`kRecovery` |
| `hard_state_path` 非空 | `hard_state` + Load 已执行 | `kHardState` |
| `peers` 非空 | `cluster_ports` + `transport` | `kTransport` |
| `state_machine == "sql"` 且 `enable_sql` | `sql_service` + handler 已设置 | `kSqlService` |
| 任何情况 | `cluster_ports` 至少 `{port}`、`transport` 非空 | `kTransport` |

这些断言在 `Build()` 内完成（返回错误，不抛异常）；`ReplicaApp` 不再暴露任何配置 setter，
App 之后无法"补 setter"（§6.4）。

### 4.5 Build 与 Start 的分离保证

| 保证 | Build（B0–B10） | Start（§5.2） |
|---|---|---|
| 不 bind 数据端口 / 不启动 accept/worker | ✅ | 由 `server.Start()` 负责 |
| 不启动 Raft 线程 | ✅ | 由 `server.StartRaft()` 负责 |
| 不启动 HTTP 线程 | ✅（只创建对象 + 注册路由） | `http_->Start()` |
| 可启动持久化 IO 线程 | ⚠️ **可能**：`RecoverFromWal` 启动 `WalWriter` 组提交线程（现状 main 同位置），必须在文档/测试中登记；Build 失败/析构走 `server_->Shutdown()` 清理 | `wal_writer_->Stop()` 在 `Shutdown` 末尾 |
| 目录创建 | `ValidateConfig` 会探测/创建配置路径（现有语义） | 无 |
| 失败清理 | RAII：已构造组件按声明顺序析构；`WalWriter` 由 `ReplicaServer::Shutdown` 停 | Start 失败 → 回滚并转 `kStopped`（§5.6） |

### 4.6 用法示例

```cpp
// 生产（tools/bustub-replica/main.cpp 最终形态）
auto config = options.MakeConfig();                 // 工具层推导默认路径
auto app = replica::ReplicaBuilder(std::move(config))
               .WithStateMachineKind("sql")
               .WithMetrics(options.metrics_port)
               .WithOptions({.enable_sql = true, .enable_http = options.metrics_port > 0})
               .Build(&error);
if (app == nullptr) { std::cerr << "bustub-replica: " << error << "\n"; return 2; }
if (!app->Start(&error)) { std::cerr << "bustub-replica: " << error << "\n"; return 1; }
return app->Run({.sql = options.sql, .interactive = options.interactive, .serve = options.serve,
                 .wait_ms = options.wait_ms});
```

```cpp
// 嵌入式/测试（log/kv 状态机，无 BusTub；3 节点在同一进程）
for (int i = 0; i < 3; ++i) {
  auto app = replica::ReplicaBuilder(MakeConfig(i))
                 .WithStateMachineKind("kv")
                 .WithPeerHosts({})
                 .WithOptions({.enable_sql = false, .enable_http = false})
                 .Build(&error);
  ASSERT_NE(app, nullptr) << error;
  ASSERT_TRUE(app->Start(&error));
  apps.push_back(std::move(app));
}
```

---

## 5. ReplicaApp（生命周期 / 启动停机顺序 / 所有权）

### 5.1 生命周期状态机

| 状态 | 进入方式 | 允许的动作 | 离开 |
|---|---|---|---|
| `kEmpty` | 构造（仅 Builder 内部 `ReplicaApp(parts)`） | 无（对外不可见） | 立即进入 `kBuilt` |
| `kBuilt` | `Build()` 成功返回 | `Start()`；析构（自动清理 WalWriter） | `Start` → `kStarting`；析构 → `kStopped` |
| `kStarting` | `Start()` 入口（持 `state_latch_`） | 无（不可重入） | 成功 → `kRunning`；失败 → `kStopped` |
| `kRunning` | Start 全部成功 | `Run()`、`Stop()`、只读访问器 | `Stop` → `kStopping` |
| `kStopping` | `Stop()` 置位（`std::atomic` 幂等） | 无（第二次 Stop 直接返回） | `kStopped` |
| `kStopped` | Stop 完成 / Start 失败 / 析构 | 无；**禁止再次 Start** | — |

**不变量**：`Start` 只能成功一次；`Stop` 幂等且不可在 App 自己的线程内调用（App 没有"自己的线程"入口，
main 线程调用即可）；`Run` 只能在 `kRunning`。

### 5.2 Start 顺序（5 步，逐条对应 main.cpp A12–A15）

| 步 | 动作 | 失败处理 |
|---|---|---|
| S1 | `server_->Start(&error)`：bind/listen/accept 线程 | 失败 → `server_->Shutdown()` 清理 WalWriter → 状态 `kStopped` → 返回 false |
| S2 | `server_->StartRaft()`：创建 Raft 定时器线程（void，无返回值；生命周期契约见 C15-6） | 不需要回滚（void），但需检查 `shutdown_done_` 不会出现（App 状态保证） |
| S3 | `http_ != nullptr` → `http_->Start(&error)` | 失败 → `server_->Shutdown()` → `kStopped` → false（HTTP 先于 server 停的逆序） |
| S4 | `server_->SetMetrics(metrics_.get())`（**只调用一次**；注册在 `latch_` 外，B1；此时 `SetClusterPorts`/`SetTransport` 已在 Build 完成，peer/RPC 指标齐全） | 无失败路径；用 `metrics_registered_` 标志防重复 |
| S5 | SQL 模式且 `enable_txn_monitor` → 启动 `txn_monitor_` 线程（100ms 轮询，切主 abort 旧事务） | `std::thread` 构造异常 → catch → `http_->Stop()` → `server_->Shutdown()` → `kStopped` → false |

顺序与 main.cpp 的 A12–A15 一致（Start → StartRaft → HTTP → SetMetrics → txn monitor），
从而"行为不变"；`SetMetrics` 在 HTTP 之后与现状相同（`/metrics` 启动初期可能短暂为空，与现状一致）。

### 5.3 Stop / Shutdown 顺序（幂等）

| 步 | 动作 | 说明 |
|---|---|---|
| T1 | `std::atomic<bool> stopping_` CAS；已停止直接返回 | 并发/重入安全 |
| T2 | 停 `txn_monitor_`：`txn_monitor_stop_=true`；join | 必须在 `server` 停止前（它调用 `server->Propose/GetRole`） |
| T3 | `http_->Stop()`（若已 Start） | C15-9：HTTP 必须先于 server 停；registry 生命周期包住 server |
| T4 | `server_->Shutdown()` | 内部：`stopping_` → `StopRaft` → `Stop` → `WalWriter::Stop`（`tcp_transport.cpp:1570-1592`） |
| T5 | `server_.reset()`（可选，析构期做） | 释放 Server 时依赖对象仍存活；随后依赖按声明逆序析构 |
| T6 | 状态 `kStopped` | 不可重启 |

析构函数：`~ReplicaApp()` → `Stop()`（幂等）→ `if (server_) server_->Shutdown();` → 成员按声明逆序析构。
**声明顺序**（从"最晚析构"到"最早析构"）：`metrics_`、`state_machine_owner_`/`sql_state_machine_`、
`wal_storage_`、`snapshot_store_`、`snapshot_file_`、`hard_state_`、`tcp_transport_`、`faulty_transport_`、
`sql_consensus_`、`sql_service_`、`server_`、`http_`、`txn_monitor_`。
即：`txn_monitor_` 最先析构（Stop 已 join）、`http_`/`server_` 次之、依赖对象最后、`metrics_` 最后析构。

### 5.4 所有权表（App 成员）

| 成员 | 类型 | 所有权 | 被谁借用 | 约束 |
|---|---|---|---|---|
| `metrics_` | `std::unique_ptr<MetricsRegistry>` | App | server（`SetMetrics`）、sql service（`RegisterMetrics`）、http（`Render`） | 必须比 server/http/sql service 活得久（C15-9） |
| `state_machine_owner_` | `std::unique_ptr<StateMachine>`（log/kv 或覆盖工厂） | App | `StateMachineHost`（server 内） | 必须比 server 活得久 |
| `sql_state_machine_` | `std::unique_ptr<SqlCommandStateMachine>`（SQL 模式） | App | 同上 + `SqlReplicaService` | 同一对象，二选一持有 |
| `wal_storage_` | `std::unique_ptr<WalStorage>`（WalLog/WalFile） | App | server（`SetWalStorage` → WalWriter） | 必须比 server 活得久（R-TH-07） |
| `snapshot_store_` | `std::unique_ptr<SnapshotStore>` | App | `SnapshotService::SetStore` | 同上 |
| `snapshot_file_` | `std::unique_ptr<SnapshotFile>` | App | `Deps().snapshot_file` | v1 legacy |
| `hard_state_` | `std::unique_ptr<HardState>` | App | `Deps().hard_state` | 同上 |
| `tcp_transport_` | `std::unique_ptr<TcpTransport>` | App | server（Raft RPC + RPC metrics） | 必须比 server 活得久 |
| `faulty_transport_` | `std::unique_ptr<FaultyRaftTransport>` | App | server（`SetTransport`） | 作为 `RaftTransport` 的装饰器，持有 `tcp_transport_.get()` |
| `sql_consensus_` | `std::unique_ptr<ServerSqlConsensus>`（内部类） | App | `SqlReplicaService` | 持有 `server_` 裸指针 |
| `sql_service_` | `std::unique_ptr<SqlReplicaService>` | App | server 的 `sql_handler_`（lambda 捕获） | 必须比 server 的 handler 活得久 |
| `server_` | `std::unique_ptr<ReplicaServer>` | App | — | 最后启动、最先停止的核心对象 |
| `http_` | `std::unique_ptr<HttpServer>`（可选） | App | — | 生命周期包在 server 外层（C15-9） |
| `txn_monitor_` | `std::thread`（可选） | App | — | Stop 必须 join |

### 5.5 线程与停止顺序

| 线程 | 创建者 | 启动 | 停止 | 备注 |
|---|---|---|---|---|
| accept `ReplicaServer::thread_` | `server_->Start()` | S1 | `Shutdown` 内 `Stop` join | 最多 20ms 轮询 |
| 每连接 worker `workers_` | accept 循环 | S1 后按连接 | `Stop` join | 每连接一个线程，`ReapWorkers` 回收 |
| Raft 定时器 `RaftNode::raft_thread_` | `server_->StartRaft()` | S2 | `Shutdown` 内 `StopRaft` join | 归 RaftNode（S5d 起） |
| WalWriter IO `wal_writer_->thread_` | `SetWalStorage` + `RecoverFromWal` | Build B7-13 | `Shutdown` 末尾 `WalWriter::Stop` | **Build 阶段就可能启动**（§4.5） |
| HTTP `HttpServer::thread_` | `http_->Start()` | S3 | T3 `http_->Stop()`（先于 server） | C15-9 |
| `txn_monitor_` | App Start S5 | S5 | T2 join（先于 http/server） | 仅 SQL 模式 |
| Unix 信号 | 无 | — | — | Phase 5 不新增（§1.3 OUT） |

### 5.6 Start 失败回滚矩阵

| 失败点 | 已启动的资源 | 回滚动作 | 终态 |
|---|---|---|---|
| S1 `server_->Start` | WalWriter（Build 期） | `server_->Shutdown()`（StopRaft no-op → Stop no-op → WalWriter::Stop） | `kStopped`，不可重试 |
| S3 `http_->Start` | accept/Raft/WalWriter | `server_->Shutdown()`（停 Raft → 网络 → WalWriter） | `kStopped` |
| S5 `std::thread` 构造异常 | accept/Raft/WalWriter/HTTP | `http_->Stop()` → `server_->Shutdown()` | `kStopped` |
| 任何异常 | — | 由 `~ReplicaApp` 的 `Stop()` 兜底（幂等） | `kStopped` |

### 5.7 `Run()` 三模式契约（从 main.cpp A16 迁移，语义逐字保持）

| 模式 | 触发 | 行为 | 返回值 |
|---|---|---|---|
| one-shot | `--sql "<stmt>"` | 只读语句 → `state_machine.ExecuteLocalSql`；写语句 → 组 `SqlCommand{origin_node, request_id++, sql}` → `Encode` → `server.Propose` → 成功再 `ExecuteLeaderSql`；输出 `OK/ERROR` + output | 0 成功；1 执行失败；2 NOT_LEADER/编码失败 |
| interactive | 无 `--sql` 且非 `--serve` | 逐行读 stdin，`Trim`，跳过空行，`\q`/`quit`/`exit` 退出；每行走同一 `run_statement` | 最后一条语句的退出码 |
| serve | `--serve` 且无 `--sql` 且非 `--interactive` | `Run()` 阻塞（1s sleep 循环）直到进程被杀/外部 Stop；启动时打印 `LEADER id=.. port=..` 或 `FOLLOWER id=.. leader=..` | 不返回（`Stop` 由析构/信号外的外部调用）；Phase 5 保持"被 SIGTERM 杀"的现状 |
| 非 SQL 模式 | `state_machine != "sql"` | `Run()` 返回错误码 2 并打印 `"run modes require sql state machine"`（嵌入式只用 Start/Stop 与 Server 访问器） | 2 |

---

## 6. 现有 20+ setter 的逐项迁移表（保留 / 废弃 / 内部化）

### 6.1 统计基线（实测）

- `ReplicaServer` 公有段 65 条声明 = 2（ctor/dtor）+ 2（deleted copy）+ **61 个兼容 API**（doc21 §2.2）。
- 其中装配相关：**20 个配置 setter + 1 个 RPC 式 `SetPeerFaults`**（§1.2.2）。
- 现有调用面：`test/recovery/` 28 个文件、`test/replica/` 5 个文件、2 个工具（`bustub-replica`、`replicationd`）
  直接调用 setter（§1.2.2 计数）；**Phase 5 不迁移这些调用方**（它们继续用旧路径，避免一次改 24 个测试文件）。

### 6.2 逐项迁移表

> 现状的两个"运行期 setter 语义"补充（Phase 5 只收口**调用面**，不改旧语义）：
> ① `SetWalStorage` 在 Start 后调用会 `wal_writer_.reset()` 重建 writer 且不 `Start()` 新 writer
> （只有再调 `RecoverFromWal` 才启动），语义本就不完整（doc23 §1.2#2）——App 路径永远不会这样做；
> ② `SetMetrics` 重复调用会重复注册（`MetricsRegistry::Register*` 无去重），App 用 `metrics_registered_` 标志保证一次。

> 分类定义：**保留** = 长期公有 API（运行期合法调用）；**内部化** = Phase 5 后新代码（Builder/App）
> 独占调用，旧 API 保留但文档标注"装配期 API，Start() 后不推荐"；**废弃候选** = 等价旧 API，
> 文档标记不推荐新代码使用，**不删除、不加 `[[deprecated]]`**（避免 CI 警告噪音，doc12 §风险 明确）。

| # | API | 现状调用方（§1.2.2） | Phase 5 分类 | Builder 中的对应动作 | 旧路径（测试/工具） | 验收 |
|---|---|---|---|---|---|---|
| 1 | `SetMaxConnections` | 1 测试 | **保留**（运行期背压） | B7-2 设置 config 值 | 不变 | `replication_protocol_test` 仍绿 |
| 2 | `SetWalStorage` | 6 文件（含 main） | **内部化** | B7-11（`WalLog`/`WalFile`） | 不变（legacy 直装） | `wal_log_test`/`compaction_test` 仍绿 |
| 3 | `SetWalFile` | 5 测试 | **废弃候选（兼容别名）** | 不直接调用（统一走 `SetWalStorage`） | 不变 | `wal_file_test`/`durability_test` 仍绿；文档标注 |
| 4 | `SetSnapshotFile` | 4 文件 | **内部化**（v1 legacy 路径，回滚/迁移需要） | B7-10（`snapshot_path` 非空时） | 不变 | `snapshot_test` 仍绿 |
| 5 | `SetSqlHandler` | 2 文件（含 main） | **保留**（外部可注入 handler；App 内部也在 B8 调用） | B8 设置 lambda → `sql_service_->Handle` | 不变 | `s4_lifecycle` 仍绿 |
| 6 | `SetStateMachine` | 8 文件（含 main） | **内部化** | B7-8（`SqlCommandStateMachine`/`LogPrefixStateMachine`/`KvStateMachine`/覆盖工厂） | 不变 | `raft_p0_regression`/`metrics_test` 仍绿 |
| 7 | `SetSnapshotStore` | 7 文件（含 main） | **内部化** | B7-9 | 不变 | `chunked_snapshot_test` 仍绿 |
| 8 | `SetSnapshotChunkBudget` | 1 测试 | **保留**（运行期调优） | B7-18 设置 config 值 | 不变 | `chunked_snapshot_test` 仍绿 |
| 9 | `SetHardState` | 3 文件（含 main） | **内部化** | B7-12 | 不变 | `durability_test` 仍绿 |
| 10 | `SetClusterPorts` | 9 文件（含 main） | **内部化** | B7-15（`config.peers`） | 不变 | 多节点测试仍绿 |
| 11 | `SetTransport` | 9 文件（含 main） | **内部化** | B5 创建 + B7-16 注入 | 不变 | `fault_rpc`/`auth` 仍绿 |
| 12 | `SetAuthToken` | 5 文件（含 main） | **内部化** | B5（transport）+ B7-3（server） | 不变 | `auth_test` 仍绿 |
| 13 | `SetFaultInjectionEnabled` | 2 文件 | **内部化** | B7-4（config 值） | 不变 | `fault_rpc_test` 仍绿 |
| 14 | `SetLeaseReadEnabled` | 2 文件 | **内部化** | B7-5（+ T14 校验前置） | 不变 | `raft_p0_regression` 仍绿 |
| 15 | `SetLeaseDurationMs` | 2 文件 | **内部化** | B7-6 | 不变 | 同上 |
| 16 | `SetMaxClockDriftMs` | 2 文件 | **内部化** | B7-7 | 不变 | 同上 |
| 17 | `SetBindAddress` | 1 文件（replicationd） | **内部化** | B7-1 | 不变 | `replicationd` 行为不变 |
| 18 | `SetMetrics` | 5 文件（含 main） | **保留**（测试/外部 registry 仍可用；App 只调用一次并有重复注册防护） | S4（Start 内一次） | 不变 | `metrics_test`/`s4_lifecycle` 仍绿 |
| 19 | `SetHeartbeatMs` | 12 文件 | **内部化** | B7-17 | 不变 | 时序测试仍绿 |
| 20 | `SetElectionTimeoutMs` | 12 文件 | **内部化** | B7-17 | 不变 | 同上 |
| 21 | `SetPeerFaults`（RPC） | 1 测试 | **保留**（不是装配 setter；网络 RPC 语义） | 不涉及 | 不变 | `fault_rpc_test` 仍绿 |
| — | `ReplicaServer(int id, int port)` | 24 个测试文件 + 2 工具（实测；doc20 口径 21 + 2） | **保留**（Builder 内部使用；测试/工具继续直接构造） | B6 | 不变 | 全部测试仍绿 |

分类计数：**保留 5**（#1/#5/#8/#18/#21）、**内部化 15**（#2/#4/#6/#7/#9–#17/#19/#20）、
**废弃候选 1**（#3）。**删除 0、签名变更 0、私有化 0**。

### 6.3 为什么 Phase 5 不删除/不 deprecate setter

1. 61 API 是 Phase 4 的交付契约（doc20 §3.3），S6 已用 `verify_s6.py` 27/27 锁定；Phase 5 删除任何公有方法
   都会让"Phase 4 兼容面不变"的承诺失效。
2. 既有测试文件（40 个测试文件中 24 个引用 `ReplicaServer`）与 2 个工具直接裸调 setter（§1.2.2 计数）；一次性迁移会让 Phase 5 的 diff 从
   "新增装配层"膨胀成"全仓 API 迁移"，无法二分回滚。
3. C15-8 的运行期 setter 语义（"兼容 + 告警，不 assert"）被 `chunked_snapshot_test` 等依赖；
   App 层只做"Builder 单次 + 无 setter"的**新路径**约束，不改旧路径。
4. Phase 6 若要做真正的"deprecate + 删除"，需要先把既有测试文件迁到 Builder（另一批任务），
   不在本阶段范围。

### 6.4 "内部化"的可执行含义与验证

| 项 | 定义 | 验证方式 |
|---|---|---|
| 内部化 | Builder 在 Build 中调用；除了 Builder/App 的 `.cpp`，Phase 5 新增代码 0 次 setter 调用 | `scripts/phase5/verify_phase5.py`：grep 新增文件中的 `\.Set[A-Z]`，命中仅允许在 `replica_builder.cpp`/`replica_app.cpp` |
| 无 setter after start（新路径） | `ReplicaApp` 不提供任何配置 setter；Builder 在 `Build()` 后进入 one-shot 终态；`Config()` 返回的副本被 App 拷贝 | `replica_app_no_setter_after_start_test`：编译期 trait + 运行期"Build 后再 Build 失败 / 改 config 不影响 App" |
| 旧路径保留 | 旧 `ReplicaServer` setter 仍可在 Start 后调用（并告警：9 个直接 + `SetWalFile` 间接） | `replica_app_no_setter_after_start_test` 的 legacy 用例 + `s4_lifecycle_regression_test` |

---

## 7. main.cpp 收缩方案

### 7.1 现状职责分解（430 行，实测）

| 职责 | 行号 | 行数（约） | 去向 |
|---|---|---|---|
| CLI 解析 + flag 判断 | 134–181 | ~48 | `options.cpp` |
| 默认路径推导 + `create_directories` | 183–200 | ~18 | `options.cpp`（工具策略） |
| Logger / pid file | 202–208 | ~7 | `main.cpp`（进程级） |
| 组件构造 + setter 装配 | 210–278 | ~69 | `ReplicaBuilder` |
| 恢复 / Start / StartRaft | 261–283 | ~23 | Builder（恢复） + App::Start（网络/Raft） |
| HTTP / metrics | 284–300 | ~17 | Builder（对象/路由） + App::Start |
| txn monitor | 302–328 | ~27 | `ReplicaApp`（Start/Stop） |
| wait_leader + 输出 | 330–346 | ~17 | `ReplicaApp::Run()` |
| SQL 执行 / 交互 / serve | 348–419 | ~72 | `ReplicaApp::Run()`（+ `ServerSqlConsensus` 移入 app） |
| 停机 + 早退 lambda | 227–233、421–428 | ~15 | `ReplicaApp`（RAII/Stop） |
| 其他（`ServerSqlConsensus` 113–132、工具函数 44–109） | — | ~80 | `ServerSqlConsensus` → `replica_app.cpp`；`GetArg/Trim` 等 → `options.cpp` |

### 7.2 目标结构与行数预算

| 文件 | 现状 | 目标 | 说明 |
|---|---|---|---|
| `tools/bustub-replica/main.cpp` | 430 | **≤ 120（目标 ~100）** | 只做参数 → config → Build → Start/Run → 返回码 |
| `tools/bustub-replica/options.h` | — | ~70 | `Options` 结构 + 解析/映射声明 |
| `tools/bustub-replica/options.cpp` | — | ~230 | 15 个既有 flag + 默认路径 + `--check-config`（新增，可选） |
| `src/bustub_replica/replica_app.cpp` | — | ~330 | 生命周期 + Run + `ServerSqlConsensus` |
| `src/bustub_replica/replica_builder.cpp` | — | ~380 | 装配顺序 |

### 7.3 目标 main.cpp 骨架（示意）

```cpp
#include <iostream>
#include "bustub_replica/replica_app.h"
#include "replication/log.h"
#include "replica_options.h"   // tools/bustub-replica/options.h

auto main(int argc, char **argv) -> int {
  bustub::replica::Options options;
  std::string error;
  if (!bustub::replica::ParseOptions(argc, argv, &options, &error)) {
    std::cerr << "bustub-replica: " << error << "\n";
    return 2;
  }
  auto config = options.MakeConfig();        // 默认路径/state_machine="sql" 在 options.cpp
  bustub::replication::Logger::Configure(false, config.node_id, options.log_level);
  options.WritePidFile();                    // 进程级副作用留在 main/options

  if (options.check_config) {                // --check-config：不构造无副作用组件
    const auto check = bustub::replication::ValidateConfig(config);
    std::cout << bustub::replication::FormatConfigCheck(check);
    return check.Ok() ? 0 : 2;
  }

  auto app = bustub::replica::ReplicaBuilder(std::move(config))
                 .WithMetrics(options.metrics_port)
                 .WithOptions({.enable_sql = true, .enable_http = options.metrics_port > 0})
                 .Build(&error);
  if (app == nullptr) {
    std::cerr << "bustub-replica: " << error << "\n";
    return 2;                                // 启动前错误：Build 已失败，无需 Shutdown
  }
  if (!app->Start(&error)) {
    std::cerr << "bustub-replica: " << error << "\n";
    return 1;                                // App 析构自动清理
  }
  return app->Run({.sql = options.sql,
                   .interactive = options.interactive,
                   .serve = options.serve,
                   .wait_ms = options.wait_ms});
}                                            // ~45 行 + include
```

### 7.4 行数预算（验收：`wc -l`）

| 文件 | 上限 |
|---|---|
| `tools/bustub-replica/main.cpp` | **≤ 120** |
| `tools/bustub-replica/options.h` | ≤ 90 |
| `tools/bustub-replica/options.cpp` | ≤ 280 |
| `src/bustub_replica/replica_app.cpp` | ≤ 400 |
| `src/bustub_replica/replica_builder.cpp` | ≤ 450 |

### 7.5 CLI 兼容矩阵（15 个既有 flag 全部保留）

| flag | 现状语义（main.cpp） | Phase 5 落点 | 兼容验收 |
|---|---|---|---|
| `--id` | int，默认 0 | `options.cpp` | 同值 → 同 `node_id` |
| `--port` | int，必填（≤0 报错 2） | `options.cpp` | `--port 0` → stderr + 退出码 2 |
| `--peers` | 逗号端口列表，空 → `{port}` | `options.cpp` | 3 节点 + 单节点 |
| `--db` | 默认 `artifacts/sql-replica/node<id>/bustub.db` | `options.cpp` | 默认路径一致 |
| `--raft-data` | 默认 `.../raft` | `options.cpp` | 目录布局一致 |
| `--snapshot-dir` | 默认 `.../snap` | `options.cpp` | 同上 |
| `--hard-state` | 默认 `.../hard_state.bin` | `options.cpp` | 同上 |
| `--sql` | one-shot 语句 | `ReplicaApp::Run` | 输出/退出码一致 |
| `--auth-token` | transport + server 双端 | Builder（B5/B7-3） | `auth_test` + e2e |
| `--pid-file` | 写 pid | `main.cpp`/`options.cpp` | `rebuild_sql_replica.sh` 依赖 |
| `--archive-dir` | `wal_log.SetArchiveDir` | Builder（B4） | `pitr_restore.sh` 依赖命名 |
| `--wait-ms` | 默认 15000 | `options.cpp` → `Run` | `rebuild_sql_replica.sh --wait-ms 3000` |
| `--metrics-port` | 0=off | Builder（B9） + App Start | `/metrics`/`/healthz`/`/readyz` |
| `--interactive` | stdin 循环 | `ReplicaApp::Run` | 输出契约 |
| `--serve` | 常驻 | `ReplicaApp::Run` | `rebuild_sql_replica.sh --serve` |

新增（可选、不破坏旧脚本）：`--check-config`、`--bind`、`--max-connections`、`--peer-hosts`、
`--snapshot-chunk-budget`、`--heartbeat`/`--election-timeout`、`--lease-read`/`--lease-duration-ms`/`--max-clock-drift-ms`、
`--allow-fault-rpc`、`--log-level`。

### 7.6 输出 / 退出码契约（脚本依赖，必须逐字保持）

| 场景 | 现状输出（main.cpp） | Phase 5 要求 |
|---|---|---|
| leader 就绪（一次性运行前） | `LEADER id=<id> port=<port>` | 逐字一致 |
| follower 就绪 | `FOLLOWER id=<id> leader=<lid>` | 逐字一致 |
| 非 leader 写 | `NOT_LEADER leader=<lid>` | 逐字一致；退出码 2 |
| 写成功 | `OK` + output | 逐字一致；退出码 0/1 |
| 读成功/失败 | `OK`/`ERROR` + output | 逐字一致 |
| 端口缺失 | `bustub-replica: --port is required`（stderr） | 逐字一致；退出码 2 |
| id 越界 | `bustub-replica: --id must be within --peers` | 逐字一致；退出码 2 |
| 启动失败 | `bustub-replica: cannot bind port <p>` | 语义一致（Build/Start 分档后可加阶段前缀，但保留原文） |

> 依赖方：`scripts/linux/rebuild_sql_replica.sh`（`--serve`、`--pid-file`、`--metrics-port`、
> `/readyz` 轮询、`--wait-ms 3000`）；`scripts/linux/pitr_restore.sh`（启动参数说明）。S5 验收必须
> 实际跑 `rebuild_sql_replica.sh` 的 flag 组合（可用 `--force` + 临时目录做 dry-run）。

### 7.7 早退 / 错误路径（R-TH-07 的正面修复）

- **Build 之前**：只有参数/配置错误，直接返回，无资源。
- **Build 失败**：Builder 的 RAII 负责已构造组件（含 WalWriter 线程）清理，返回 `nullptr` + error。
- **Start 失败**：App 内部回滚（§5.6），析构兜底；main 直接返回 1。
- **Run 期间**：语句级错误返回码；进程级异常（fatal）由既有 `std::terminate` 语义承担（Phase 5 不新增信号处理）。
- 删除 `shutdown_and_fail` lambda 与"server 先声明、依赖后声明"的隐式析构顺序（`main.cpp:221-226` 注释），
  由 App 的所有权声明顺序取代。

---

## 8. 测试清单与验收命令

### 8.1 新增测试文件与用例（5 个文件，~40 例）

**`test/replica/replica_config_test.cpp`（~11 例）**

1. `DefaultsMatchDocumentedTable`：§3.3 默认值抽查（node_id/port/state_machine/heartbeat/election/lease/metrics）。
2. `LoadFromFileParsesLegacyKeys`：`node_id/port/peers/wal/metrics_port/election_timeout_ms`（对齐 `metrics_test`）。
3. `LoadFromFileParsesNewKeys`：`bind_address/auth_token/max_connections/peer_hosts/lease_*/metrics_bind/db/snapshot_chunk_budget`。
4. `LoadFromFileRejectsUnknownKey`：保持 `"unknown config key"` 文案。
5. `RejectsInvalidPortsAndNodeId`（0/65536/node_id=-1）。
6. `RejectsDuplicatePeerPortsAndOutOfRangeNode`。
7. `RejectsMetricsPortEqualRaftPort`。
8. `RejectsSqlWithoutDbPath`（`state_machine="sql"` + 空 `db_path`）。
9. `RejectsUnsafeLeaseConfig`（`lease_read=true` 且 `lease+drift+20 >= election_timeout`；T14 前置后为 error）。
10. `RejectsObjectStoreUriUntilPhase6`。
11. `AcceptsValidConfigAndCreatesDirectories`（沿用 `startup_test` 语义，验证校验会建目录/探测可写）。

**`test/replica/replica_builder_test.cpp`（~9 例）**

1. `BuildsMinimalSingleNodeWithLogStateMachine`（无持久化，`peers` 空，`state_machine="log"`）。
2. `BuildFailsWhenConfigInvalid`（port=0 / id 越界 / bind 非法 / sql 无 db）。
3. `BuildFailsOnWalOpenError`（`data_dir` 指向已存在文件）。
4. `BuildFailsOnRecoveryError`（写入损坏 WAL 后重建，断言 `stage=recovery`（或 `recover`）错误串）。
5. `BuildDoesNotBindPort`（两个 App 用同一 port 都能 Build；第二个 Start 失败）。
6. `BuilderIsOneShot`（第二次 Build 返回 `kAlreadyBuilt`）。
7. `StateMachineOverrideIsOwnedByApp`（自定义 fake `StateMachine`；Build 后指针有效，App 析构后无 UAF/ASan 报告）。
8. `BuildThenDestroyWithoutStartStopsWalWriter`（有 `data_dir` 时 Build 后不 Start 直接析构：不挂起、无泄漏）。
9. `FaultyTransportIsInstalled`（`server->SetPeerFaults` 在有 `--allow-fault-rpc` 配置时可用；无配置时拒绝）。

**`test/replica/replica_app_test.cpp`（~10 例）**

1. `StartStopLifecycle`：Start true → 再 Start false → Stop → Stop 幂等 → Start after Stop false。
2. `MetricsRegisteredExactlyOnce`：`Render()` 中 `raft_term`/`raft_commit_index`/`sql_fenced` 等存在且**不重复**。
3. `HttpMetricsAndReadyEndpoints`（POSIX）：`/metrics` 200 且含 `raft_log_last_index`；`/healthz` 200；`/readyz` 在 leader 就绪后 200。
4. `SqlHandlerBeforeLeaderReturnsNotLeader`：`HandleSql` 返回 `not_leader`。
5. `SingleNodeProposeCommitsAndApplies`：单节点 SQL app → wait leader → Propose 一条 → `LastApplied == CommitIndex`。
6. `StartFailureRollsBack`（占用端口后 Start=false，状态 Stopped，无残留线程）。
7. `DestructorStopsAllThreads`（scope 内 Start 后直接离开作用域；看门狗 5s 防挂起）。
8. `RunOneShotReadOnlyAndWriteReturnCodes`：`Run({.sql="SELECT 1"})` 返回 0；写返回 0；非法 SQL 返回 1；follower 写返回 2。
9. `RunRejectsNonSqlMode`（log 模式返回 2）。
10. `RunInteractiveExitOnQuit`（stdin 注入 `\q`）。

**`test/replica/replica_app_no_setter_after_start_test.cpp`（~6 例）**

1. `AppHasNoConfigSetters`（编译期 SFINAE/`requires` 探测 `&ReplicaApp::SetPort` 不存在；用 `static_assert`）。
2. `BuilderCannotBuildTwice`。
3. `MutatingConfigAfterBuildDoesNotAffectApp`（Build 后改 `builder.Config().port`，App `Server()->Port()` 不变）。
4. `AppStartTwiceRejectedAndStopIdempotent`。
5. `LegacySetterAfterStartStillWarns`（`ReplicaServer` 直接构造 + Start 后 `SetTransport`：接受并产生 `setter_after_start` warning——保留 C15-8 兼容；复用 `s4_lifecycle` 的 Logger sink 技巧）。
6. `AppHasNoPublicStartRaft`（Raft 启停由 Start/Stop 封装；避免测试绕过生命周期）。

**`test/replica/replica_app_embedded_test.cpp`（~8 例）**

1. `EmbeddedThreeNodeBuildAndElect`（3 个 App，`KvStateMachine`，独立端口/transport，全部 Start + `WaitForLeader`）。
2. `EmbeddedReplicationAppliesOnAllNodes`（leader Propose → 3 节点 `LastApplied`/值一致）。
3. `EmbeddedAppsAreIsolated`（两个独立 App；停一个不影响另一个；metrics 各自独立）。
4. `EmbeddedRestartPreservesWal`（temp 目录 + 重启新 App，恢复 `LogSize/CommitIndex`）。
5. `EmbeddedSnapshotRoundtrip`（`snapshot_dir` + `KvStateMachine` 序列化；`TakeSnapshot` 后重启恢复）。
6. `EmbeddedLogKvModeDoesNotRequireBusTub`（`Sql() == nullptr`，不构造 `SqlCommandStateMachine`）。
7. `EmbeddedStopFromMainThreadDoesNotHang`（看门狗）。
8. `EmbeddedNoNetworkSideEffectsBeforeStart`（Build 后 connect 失败/无监听）。

### 8.2 修改测试

> P0（T09/T14）自身的测试改动（`snapshot_state`/`log_replication`/`durability`/`append_batch`/`multi_node`
> 或新增 `apply_exactly_once_test`）在 §9 P0 里独立验收，不属于 Phase 5 主体 diff；Phase 5 主体的测试改动只有下表。

| 文件 | 改动 | 目的 |
|---|---|---|
| `test/recovery/startup_test.cpp` | 增加新字段/新规则用例（`peer_hosts`、`bind_address`、`object_store_uri`、SQL db、lease 关系）；保留原 6 例语义 | 证明 `replicationd --check-config` 不回退 |
| `test/recovery/metrics_test.cpp` | **不改**（现有 config 解析用例继续覆盖 legacy key + unknown key；新 key 用例放 `replica_config_test`） | 降低回归面 |
| `test/replica/s4_lifecycle_regression_test.cpp` | **不改**（C15-8/生命周期契约的证据；Phase 5 与它正交） | 保持 |
| `test/recovery/*` 其余文件（`startup_test.cpp` 之外，32 个 cpp） | **不改**；用旧 `ReplicaServer` 路径继续跑 | 证明零迁移 |

### 8.3 CI target 变更

`scripts/linux/ci.sh:30` 的 `TARGETS`：

| 阶段 | 数量 | 内容 |
|---|---|---|
| 现状 | 38 | 见 `ci.sh:30` |
| S1 | 40 | + `log_recovery_test`、+ `s4_lifecycle_regression_test`（补 doc21 R-05 / R-CI-01 缺口） |
| S2 | 41 | + `replica_config_test` |
| S3 | 42 | + `replica_builder_test` |
| S4 | 44 | + `replica_app_test`、+ `replica_app_no_setter_after_start_test` |
| S6 | 45 | + `replica_app_embedded_test` |

全量 CI 每阶段用例数将从 213 增加约 40（新测试）×4 构建；预算见 §8.6。

### 8.4 验收命令（可复制执行）

```bash
# ── 0. 环境（Linux/WSL2；Windows 见 §8.4 第 8 步）────────────────────────
cd /path/to/bustub-master

# ── 1. 重新 configure（新增源文件 + test GLOB 必须重新配置）─────────────
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo

# ── 2. 构建 + 单测（S2–S6 每步增量跑对应 target）──────────────────────
cmake --build build-linux -j"$(nproc)" --target \
  bustub-replica replicationd \
  replica_config_test replica_builder_test replica_app_test \
  replica_app_no_setter_after_start_test replica_app_embedded_test startup_test
for t in replica_config_test replica_builder_test replica_app_test \
         replica_app_no_setter_after_start_test replica_app_embedded_test startup_test; do
  ./build-linux/test/$t --gtest_brief=1 || exit 1
done

# ── 3. 静态门禁（每步都跑）──────────────────────────────────────────────
python3 scripts/phase5/verify_phase5.py .        # 61 API 快照/单一定义/main 行数/CLI flag/不改清单
bash scripts/linux/check_layers.sh               # 含新增反向依赖检查
python3 scripts/lint_docs.py                     # 文档链接/围栏/符号
wc -l tools/bustub-replica/main.cpp              # ≤ 120

# ── 4. CLI 冒烟（单节点）────────────────────────────────────────────────
./build-linux/bin/bustub-replica --check-config --id 0 --port 28100 --peers 28100; echo $?  # 期望 0
./build-linux/bin/bustub-replica --check-config --port 0; echo $?                          # 期望 2
rm -rf /tmp/p5 && mkdir -p /tmp/p5
./build-linux/bin/bustub-replica --id 0 --port 28100 \
  --db /tmp/p5/bustub.db --raft-data /tmp/p5/raft --snapshot-dir /tmp/p5/snap \
  --hard-state /tmp/p5/hs.bin --sql "CREATE TABLE t(v int);"; echo $?                      # 期望 0

# ── 5. 3 节点 SQL e2e（POSIX；S6 新增脚本）───────────────────────────────
bash scripts/linux/verify_phase5.sh --base-port 28200   # 起 3 节点 + bustub-sql-client + /readyz + 重启校验

# ── 6. 既有部署演练不回退（replicationd 路径不变）───────────────────────
BUILD_DIR=build-linux bash scripts/linux/verify_p4.sh 23000
BUILD_DIR=build-linux SOAK_SECONDS=20 bash scripts/linux/verify_p5.sh 24200
BUILD_DIR=build-linux bash scripts/linux/verify_backup.sh

# ── 7. CI ───────────────────────────────────────────────────────────────
bash scripts/linux/ci.sh --quick          # 期望 7/7 PASS（阶段数随 TARGETS 变化仍为 7）
bash scripts/linux/ci.sh                  # Linux/WSL2 全量：14/14；ASan/TSan/UBSan 0；coverage ≥ 79%

# ── 8. Windows（必须 reconfigure + 重建）────────────────────────────────
cmake -S . -B build -G Ninja
cmake --build build -j
./build/test/replica_config_test.exe --gtest_brief=1
# ... 其余 4 个新测试 + 既有 39 target（T18 口径）
```

### 8.5 DoD 门禁（Phase 5 完成判定，全部满足才签字）

| # | 门禁 | 判据 |
|---|---|---|
| D1 | 结构 | `verify_phase5.py` 全 PASS：61 API 与 S1 基线逐字一致、`ReplicaConfig` 单一定义、main ≤120 行、CLI flag 集不变、禁止修改清单未被触碰 |
| D2 | 配置 | `replica_config_test` + `startup_test` 全绿；`--check-config` 对 6 个坏配置返回 2、对好配置返回 0 |
| D3 | Builder | `replica_builder_test` 全绿（Build 无网络副作用、漏装配被拒、one-shot） |
| D4 | App | `replica_app_test` + `replica_app_no_setter_after_start_test` 全绿（生命周期/幂等/失败回滚/无 setter） |
| D5 | Embedded | `replica_app_embedded_test` 全绿（3 节点、Kv/Log、重启、快照、无 BusTub） |
| D6 | e2e | `verify_phase5.sh` PASS（单节点/3 节点/重启/readyz） |
| D7 | 旧路径 | 既有 38 个 CI target 全绿；`verify_p4.sh`/`verify_p5.sh`/`verify_backup.sh` PASS |
| D8 | sanitizer/覆盖率 | ASan 0、TSan 0 race、UBSan 0、Valgrind 0 error/0 leak；coverage ≥ 79%（新 config/startup 增量的覆盖不得拉低） |
| D9 | Windows | reconfigure + 重建 0 error/0 warning；新 5 个测试通过；既有 39 target 与 post-T18 基线一致 |
| D10 | 文档 | 新增 Phase 5 完成报告（建议 doc24）+ `00_总纲`/`11` 回填；`python3 scripts/lint_docs.py` PASS |
| D11 | 前置/豁免 | T09 完成（或书面豁免 + 目标批次）；T14 完成或书面豁免（doc22 §10.3 D1 + doc17 §6.7 双登记） |

### 8.6 时间/稳定性预算

- 新测试单次运行估计：config <1s、builder ~2–5s、app ~5–10s（含启停/HTTP/leader 等待）、
  no-setter <2s、embedded ~10–20s（3 节点 + 重启 + 快照）；合计 ~20–40s。
- 四构建阶段（base/ASan/TSan/UBSan）各 +20–40s；coverage 阶段 +20s 左右。
- full CI 现状 308s（doc20 §4.1）；Phase 5 后预计 380–480s。若超 10 分钟，S7 评估把
  `replica_app_embedded_test` 放 quick+full、其余新测试只进 quick（由 lead 决定，§10.3 D4）。

---

## 9. 分步执行顺序（P0 + S1–S7，每步写范围 / 验收 / 回滚点）

> 执行纪律：每步一个可独立编译/测试/回滚的提交；**不修改"不改变项"（§2.3）**；每步结束更新
> `artifacts/ci/p5_sN_before/`（下一步要改的文件的快照）与 `after.sha256`。
> **执行结果（2026-11-28）：P0 + S1–S7 已全部执行完成；实际交付与计划的偏差见 §0.0 与
> [`24_Phase5完成报告.md`](24_Phase5完成报告.md)。**
> 回滚命名：`p5_p0_before`、`p5_p0_after`、`p5_s1_after` … `p5_s7_after`；恢复方式与 doc20 §7.3 相同（文件快照）。

### P0（前置）：T09 + T14 正确性收口

| 项 | 内容 |
|---|---|
| 目标 | 关闭 doc20 §6 / doc21 §8.2 的 P1：R-SNAP-10、R-INV-06、R-INV-09（T09）；R-INV-11..15（T14，或书面豁免） |
| 写范围 | `src/include/replication/snapshot_service.h`、`src/replication/snapshot_service.cpp`、`src/include/replication/raft_node.h`、`src/replication/raft_node.cpp`、`src/replication/tcp_transport.cpp`（仅构造期接线/复用）、`src/include/replication/tcp_transport.h`（注释）；`test/recovery/{snapshot_state,log_replication,durability,append_batch,multi_node}.cpp` 或新增 `test/recovery/apply_exactly_once_test.cpp` |
| 动作 | 按 §1.4 引用 doc17 T09/T14 任务卡（C1–C5）；T09 的清空：`TakeSnapshot` 与 `apply_mutex_` 串行（`SnapshotContext::apply_guard`）、`MajorityIndexLocked` 用 `persisted_index_`、WAL 失败 `log_.TruncateFrom`；T14：lease 参数校验、ReadIndex `reply.term==term`、多数派 predicate 收敛 |
| 验收 | T-03/T-04/T-05/T-15、T-09/T-10 全绿；`snapshot_state`/`chunked_snapshot`/`compaction`/`durability`/`crash_matrix`/`multi_node ×10` 全绿；TSan 0；`bash scripts/linux/ci.sh --quick` PASS |
| 回滚点 | `artifacts/rollback/p5_p0_before/`（7 文件）+ 失败回退到 R6_after（doc20 §7.3） |
| 依赖 | 无；与 S1 的"写脚本/建目录"可并行，但 **S1 基线哈希在本步之后** |
| 估时 | 1.5–2.5 人日 |

### S1：基线冻结 + 静态门禁脚本 + CI 补 2 target

| 项 | 内容 |
|---|---|
| 目标 | 冻结 Phase 5 起点；建立后续每步可复跑的静态门禁；补 doc21 R-05/R-CI-01 的两个缺口 target |
| 写范围 | 新增 `scripts/phase5/verify_phase5.py`、`artifacts/ci/p5_s1_baseline/**`；修改 `scripts/linux/ci.sh`（TARGETS +2） |
| 动作 | ① 用 `sha256sum` 记录 §2.3 全部"不改变项"文件 + P0 后 4 核心文件；② 提取 `tcp_transport.h` 公有段到 `public_api_61.txt`（复用 `verify_s6.py` 的 `methods()/strip_comments()` 逻辑，允许复制脚本片段）；③ 把旧 `main.cpp` 的 15 个 CLI flag 列表固化为期望集；④ `ci.sh` 加 `log_recovery_test`、`s4_lifecycle_regression_test` |
| 验收 | `python3 scripts/phase5/verify_phase5.py .` PASS（对基线自身）；`bash scripts/linux/ci.sh --quick` 7/7；`artifacts/ci/p5_s1_baseline/after.sha256` 生成 |
| 回滚点 | 不涉及源码；删除新增脚本/artifacts 即回到 P0 完成树（`p5_p0_after`） |
| 依赖 | P0 |
| 估时 | 0.5 人日 |

### S2：`ReplicaConfig` 扩展 + `ValidateConfig` + 测试

| 项 | 内容 |
|---|---|
| 目标 | §3 的字段/校验落地；`replicationd --check-config` 行为不回退；bustub-replica 仍用旧装配路径（此时未接 Builder） |
| 写范围 | `src/include/replication/config.h`、`src/replication/config.cpp`、`src/include/replication/startup.h`、`src/replication/startup.cpp`、`test/recovery/startup_test.cpp`、新增 `test/replica/replica_config_test.cpp`、`ci.sh`（+1） |
| 动作 | 加 13 字段 + 新 key 解析 + 校验（§3.4）；`--check-config` 保持 `ValidateConfig` 单入口；`startup_test` 扩写；`replica_config_test` 落地 |
| 验收 | `startup_test` + `replica_config_test` 全绿；`replicationd --check-config` 对 6 组既有配置（附录 B 的 golden）输出与 S1 基线一致（仅允许新增 warning）；`metrics_test.ConfigParsesKnownKeysAndRejectsUnknown` 仍绿 |
| 回滚点 | `artifacts/ci/p5_s2_before/`（config/startup/2 测试 + ci.sh）；失败恢复后回 `p5_s1_after` |
| 依赖 | S1 |
| 估时 | 1 人日 |

### S3：`ReplicaBuilder`（构造顺序 + 漏装配检测 + 测试）

| 项 | 内容 |
|---|---|
| 目标 | §4 落地；Build 能构造出完全装配的 `ReplicaApp`；不改 main（main 仍在旧路径） |
| 写范围 | 新增 `src/include/bustub_replica/replica_builder.h`、`src/bustub_replica/replica_builder.cpp`、`test/replica/replica_builder_test.cpp`；修改 `src/bustub_replica/CMakeLists.txt`、`scripts/linux/check_layers.sh`（反向依赖检查）、`ci.sh`（+1） |
| 动作 | 14 阶段 Build（§4.3）；B7 固定 setter 顺序；`AssembledParts` 检测；错误分类；`WithStateMachine` 覆盖；`Validate()` 复用 `ValidateConfig` |
| 验收 | `replica_builder_test` 全绿；`check_layers.sh` 新增规则 PASS；`wc -l src/bustub_replica/replica_builder.cpp` 在预算内；`verify_phase5.py`（此时允许 Builder 的 setter 调用白名单） |
| 回滚点 | `artifacts/ci/p5_s3_before/`（CMake/check_layers/ci + 新增文件不存在）；失败删除 3 个新文件 + CMake 行回退 |
| 依赖 | S2 |
| 估时 | 1.5 人日 |

### S4：`ReplicaApp` 生命周期 + 无 setter / 失败回滚测试

| 项 | 内容 |
|---|---|
| 目标 | §5 落地：Start/Stop/幂等/Run/所有权；Builder 返回可运行的 App（但 main 尚未切换） |
| 写范围 | 新增 `src/include/bustub_replica/replica_app.h`、`src/bustub_replica/replica_app.cpp`、`test/replica/replica_app_test.cpp`、`test/replica/replica_app_no_setter_after_start_test.cpp`；修改 `src/bustub_replica/CMakeLists.txt`、`ci.sh`（+2） |
| 动作 | 生命周期状态机、Start 5 步、Stop 6 步、`ServerSqlConsensus` 迁入、`Run()` 三模式、事务监控线程、析构兜底 |
| 验收 | 2 个新测试全绿（含看门狗/ASan scope 用例）；`replica_app_test` 的 metrics/HTTP/Run 退出码与 main 现状逐项比对；`ci.sh --quick` PASS |
| 回滚点 | `artifacts/ci/p5_s4_before/`；失败回 S3 完成树（main 未变，风险低） |
| 依赖 | S3 |
| 估时 | 1.5 人日 |

### S5：`main.cpp` 收缩 + `options.{h,cpp}` + CLI 契约验收

| 项 | 内容 |
|---|---|
| 目标 | §7 落地：main ≤120 行；15 个既有 flag/输出/退出码逐字保持；`shutdown_and_fail` 删除 |
| 写范围 | 新增 `tools/bustub-replica/options.h`、`tools/bustub-replica/options.cpp`；修改 `tools/bustub-replica/main.cpp`、`tools/bustub-replica/CMakeLists.txt`、`ci.sh`（如需要观察项） |
| 动作 | CLI 解析/默认路径/`--check-config`；main 只做 Build→Start→Run；运行模式迁 `ReplicaApp::Run`；`ServerSqlConsensus` 已移出 |
| 验收 | ① 单节点 one-shot 冒烟（§8.4.4）输出/退出码与 S4 前的旧二进制一致（旧二进制提前拷到 `/tmp/p5_old_bin` 做 golden）；② `--port 0`/`--id 越界` 退出码 2；③ `rebuild_sql_replica.sh` 的 flag 组合可解析并走到 `--serve` + `/readyz` 轮询阶段；④ `verify_p4/p5` 仍 PASS（replicationd 不变） |
| 回滚点 | `artifacts/ci/p5_s5_before/`（main.cpp + tools CMake + 旧二进制）；失败恢复 main.cpp 并删除 options.* |
| 依赖 | S4 |
| 估时 | 1 人日 |

### S6：嵌入式测试 + 3 节点 e2e 脚本

| 项 | 内容 |
|---|---|
| 目标 | §8.1 embedded 8 例 + `scripts/linux/verify_phase5.sh`（POSIX）落地；CI target 到 45 |
| 写范围 | 新增 `test/replica/replica_app_embedded_test.cpp`、`scripts/linux/verify_phase5.sh`；修改 `ci.sh`（+1） |
| 动作 | 3 节点 Kv 集群、重启恢复、快照、无 BusTub；e2e：起 3 个 `bustub-replica --serve` + `bustub-sql-client --ports` + `/readyz` + 重启后 SELECT |
| 验收 | embedded 8 例全绿；`bash scripts/linux/verify_phase5.sh` PASS（退出码 0，日志归档 `artifacts/ci/p5_s6_e2e/`）；`ci.sh --quick` PASS（45 target） |
| 回滚点 | `artifacts/ci/p5_s6_before/`；失败删 2 个新文件 + ci.sh 行回退 |
| 依赖 | S4（S5 可并行，但 e2e 用收缩后的 main 更有价值 → 串行） |
| 估时 | 1 人日 |

### S7：全量验证 + 文档回填 + 最终快照

| 项 | 内容 |
|---|---|
| 目标 | DoD §8.5 全部满足；Phase 5 完成报告（建议 doc24）+ `00_总纲`/`11` 回填；最终回滚基线 |
| 写范围 | 新增 `docs/整合/24_Phase5完成报告.md`（建议编号）；修改 `docs/整合/00_总纲.md`、`docs/整合/11_Phase1-6检查与剩余问题.md`；`artifacts/ci/p5_final/**`（全量日志、哈希、SUMMARY） |
| 动作 | Linux 全量 CI（14/14）+ coverage/sanitizer；Windows reconfigure + 重建 + 新测试；capture `/metrics` 前后名称集合（对比 pre-S5 二进制）；`verify_backup.sh`、`verify_p4/p5`；更新完成报告（含 T09/T14 状态、残余风险、不能声称项） |
| 验收 | §8.5 D1–D11 全过；文档 lint PASS；最终树哈希写入 `artifacts/ci/p5_final/after.sha256` |
| 回滚点 | `p5_s6_after`（S7 只改文档/证据；代码回滚点即 S6 完成树） |
| 依赖 | S1–S6 全部 |
| 估时 | 1 人日 |

### 9.1 并行/串行判定

| 关系 | 判定 |
|---|---|
| P0 ∥ S1 | 允许（文件不相交；S1 基线哈希在 P0 完成后拍） |
| S2 → S3 → S4 | **串行**（config → builder → app 的 API 依赖链） |
| S5 ∥ S6 | 理论并行；但 e2e 用收缩后 main 更有价值，默认串行，进度紧时可 S5/S6 交换 |
| S7 | 必须最后 |
| 与 Phase 4 证据归档 | 不冲突；`artifacts/ci/t16_s6/**` 只读，不清理（doc20 R-ROLL-01） |

---

## 10. 风险与不改变项

### 10.1 不改变项（Phase 5 的硬承诺）

| # | 对象 | 承诺 | 复核方式 |
|---|---|---|---|
| U1 | wire 帧 | 帧头 `kMagic=0x314C5242`、wire `kProtocolVersion=3`（`tcp_transport.cpp:285-286`）不变；39 个 `Encode*/Decode*`/`FillAppendEntries` 不重写 | `verify_phase5.py` 禁止修改 `tcp_transport.cpp` 的 wire 段（P0 允许的 hunk 白名单） |
| U2 | 消息结构 | `raft_messages.h` / `client_messages.h` 逐字节不变 | S1 哈希 + S7 复核 |
| U3 | disk | WAL segment/record、`SnapshotStore` MANIFEST v2、`SnapshotFile` v1、`HardState` magic、`SqlCommand` v2/v3、SQP5 快照格式不变 | S1 哈希 + 既有 durability/crash_matrix/snapshot 测试 |
| U4 | 61 API | `ReplicaServer` 65 条公有声明逐字不变（含 20 setter 签名/语义） | S1 提取 `public_api_61.txt`，每步 `verify_phase5.py` 比对 |
| U5 | Raft 契约 | `latch_` 唯一 Raft 锁、C15-2 锁序、C15-4 释放后重取、C15-6 线程归属不变（P0 修复不改变这些契约） | doc15 逐条 + TSan；P0 验收含 `s4_lifecycle`/`raft_p0` |
| U6 | 构建 | 根 `CMakeLists.txt`、`test/CMakeLists.txt`、build type/选项不变（只加对象库源文件） | S1/S7 哈希 |
| U7 | `replicationd` | CLI、配置 key、`--check-config`、启动/停机行为不变 | `verify_p4.sh`/`verify_p5.sh`/`verify_backup.sh` + `startup_test` |
| U8 | 既有测试文件 | 用例语义不变（40 个测试文件中只允许 `startup_test.cpp` 扩写 + 5 个新增测试文件） | S7 diff 审查 |
| U9 | `version.h` | wire 常量冻结；`kReplicationVersion` 是否升版见 §10.3 D5 | 附录 B |

### 10.2 风险表

| ID | 级别 | 风险 | 影响 | 缓解/验收 |
|---|---|---|---|---|
| R-P5-01 | **P1** | `ReplicaConfig` 双源/同名（doc10 新头 vs 现有 config.h） | 编译/行为分叉 | §3.1 决策：只扩展 `config.h`；`verify_phase5.py` 断言全仓 `struct ReplicaConfig` 仅 1 处 |
| R-P5-02 | **P0** | Builder 装配顺序错（状态机/快照/WAL/恢复顺序） | 恢复看不到快照 → 数据不一致/静默丢数据 | §4.3 固定顺序表 + `replica_builder_test` 的恢复失败用例 + S6 重启恢复 e2e + 代码评审对照 `main.cpp` 原顺序 |
| R-P5-03 | **P1** | App 生命周期/UAF/join 自己（R-TH-07） | 崩溃/挂起 | §5.3 停机顺序 + 析构兜底；看门狗测试；ASan/TSan；`s4_lifecycle` 回归 |
| R-P5-04 | P2 | Build 副作用（`RecoverFromWal` 启动 WalWriter 线程、ValidateConfig 建目录） | 测试难隔离/资源泄漏 | §4.5 显式登记；`BuildThenDestroyWithoutStart` 用例；测试用 temp 目录 |
| R-P5-05 | **P1** | main 收缩导致 CLI/输出/退出码漂移 | 脚本（`rebuild_sql_replica.sh`）失败 | §7.5/7.6 契约表 + 旧二进制 golden 对比 + S5 验收 |
| R-P5-06 | **P1** | 无意触碰 61 API / wire / disk | Phase 4 兼容性承诺失效 | S1 哈希 + `verify_phase5.py` 白名单；不修改清单（§2.3） |
| R-P5-07 | P2 | test GLOB 未 reconfigure → 新测试不构建 | 假绿 | §2.5；S1–S7 验收命令都含 reconfigure；Windows 单独 reconfigure |
| R-P5-08 | P2 | full CI 时间增长/新测试 flake | CI 不稳定 | §8.6 预算；新测试用固定端口段 + 看门狗 + `WaitUntil`；必要时 S7 调整矩阵（D4） |
| R-P5-09 | **P1** | T09/T14 未收口却签 Phase 5 | 正确性风险被"重构完成"掩盖 | §1.4 前置/豁免双登记；Phase 5 完成报告（doc24）残余风险必列；D11 门禁 |
| R-P5-10 | P2 | App 对 log/kv 模式的 Run 支持不完整 | 嵌入式误用 | §5.7 明确 non-SQL 返回 2；embedded 测试只 Start/Stop/Server 访问 |
| R-P5-11 | P2 | metrics 重复注册/悬垂（registry/HTTP/server 生命周期） | `/metrics` 重复行或 UAF | App 只调一次 `SetMetrics` + 标志；§5.4 顺序；`metrics_test` + `replica_app_test` |
| R-P5-12 | P3 | `object_store_uri` 预留字段与 Phase 6 冲突 | 将来改造 | Phase 5 非空即 error（fail-fast），Phase 6 再实现 |
| R-P5-13 | P3 | 文档编号/链接/lint | docs check 红 | `python3 scripts/lint_docs.py`；doc22/23 按 `00_总纲` 登记 |
| R-P5-14 | P2 | Windows 构建（新文件/GLOB/测试） | Windows 缺失 target | S7 单独 reconfigure + 新测试 + 既有 39 target 复跑（T18 纪律） |
| R-P5-15 | P2 | `replicationd` 的既存生命周期缺口（9 处早退不 `Shutdown`、依赖声明晚于 server） | 该工具在启动失败路径仍有 R-TH-07 型 UAF 窗口 | Phase 5 明确不修（§1.3 OUT）；doc23 §0.6/§6 已登记，Phase 5 完成报告（doc24）保留为 Phase 6 项 |

### 10.3 待 lead 决策（执行前必须拍板）

| # | 决策 | 选项 | 默认建议 |
|---|---|---|---|
| D1 | T14 修 vs 豁免 | (a) 按 doc17 T14 实现（+0.5–1 人日）；(b) 正式豁免 + Phase 5 只在 config 做结构性校验 | **(a)**；若选 (b)，§1.4 的豁免文本必须进 doc17 §6.7 + 完成报告（doc24） |
| D2 | App 是否支持 log/kv 模式的 `Run` | (a) 只支持 Start/Stop/Server 访问（Phase 5 够用）；(b) 为 log/kv 实现 CLI | **(a)**，Phase 6 再扩 |
| D3 | `replicationd` 是否 Phase 5 内迁移到 App | (a) 不迁移（本文默认）；(b) Phase 5.5 单列任务 | **(a)**；迁移需要 idle/import/check-config 语义，风险高 |
| D4 | 新测试进 CI 的矩阵 | (a) 全部 5 个进 quick+full；(b) embedded 只进 full | **(a)** 先试；若 full 超 10 分钟改 (b) |
| D5 | `kReplicationVersion` 是否 0.4.0 → 0.5.0 | (a) 升（可见版本变化，日志/`--version`）；(b) 保持 | **(a)** 在 S7 与 release 节奏一起定；wire 常量不动 |
| D6 | `--config` 文件是否给 bustub-replica | (a) Phase 5 不加（只 CLI）；(b) 加 `--config` 复用 config.cpp | **(a)**，避免扩大范围 |

### 10.4 不能声称（Phase 5 完成报告的文字边界）

1. ❌ "Phase 5 完成 = Ports & Adapters 全量重构完成"：`replicationd` 未迁移、`ObjectStore` 未做、
   RaftNode 未自包含（doc21 R-10）、指标注销句柄未做（R-TH-08）。
2. ❌ "所有已知风险清零"：T09/T14 未闭环时 R-SNAP-10/R-INV-06/09/11..15 仍在；Windows 无 TSan。
3. ❌ "零 flake / 全平台全绿"：Phase 4 已有 R-WIN-02 墙钟 benchmark flake（doc20 §6），Phase 5 不改变该测试；
   新增测试必须以固定端口 + 看门狗 + 重试阈值降低自身 flake。
4. ❌ "生产级分布式 SQL"：SQL RPC 无版本协商、大库流式快照/PITR/mTLS/多租户/成员变更均未实现
   （与 `00_总纲` §3 口径一致）。
5. ✅ 可以声称（满足 D1–D11 后）："Phase 5 装配层收口完成：`ReplicaConfig`/`ReplicaBuilder`/`ReplicaApp`
   落地，`main.cpp` 430→≤120 行，61 API/wire/disk 不变，新增 5 个测试 target + 嵌入式/e2e 通过；
   T09/T14 状态与残余风险见 doc24 §X。"

---

## 附录 A：现状证据（本次只读读取 / 统计）

| 证据 | 位置 | 用途 |
|---|---|---|
| `ReplicaServer` 公有段 + 61 API | `src/include/replication/tcp_transport.h:194-419`；`artifacts/ci/t16_s6/public_api_61.txt` | setter 清单/61 API 基线 |
| 构造函数 13 回调 + 15 钩子 | `src/replication/tcp_transport.cpp:1127-1182`；`src/include/replication/raft_node.h:55-113` | 现状盘点 §1.2.1 |
| 启动/停机顺序 | `tools/bustub-replica/main.cpp:134-428`；`tools/replicationd/replicationd.cpp:318-489`；`src/replication/tcp_transport.cpp:1190-1297,1570-1592` | §1.2.3/§1.2.4 |
| C15 契约 | `src/include/replication/tcp_transport.h:84-182`；`docs/整合/15_Raft锁序与线程契约.md` | 顺序/锁/线程边界 |
| 现有配置结构 | `src/include/replication/config.h:26-51`；`src/replication/config.cpp:57-118`；`src/replication/startup.cpp:75-148` | §3 扩展基础 |
| T09/T14 缺陷点 | `src/replication/snapshot_service.cpp:23-60`；`src/replication/raft_node.cpp:153-170,496-501,1011-1023,1180-1192,1290-1345` | §1.4 |
| Phase 4 最终树/风险 | `docs/整合/20_Phase4完成报告.md` §3/§6/§7；`docs/整合/21_Phase4最终审计.md` §2/§5/§8 | 不改变项/前置风险 |
| 测试与 CI | `test/CMakeLists.txt:5`（GLOB）；`scripts/linux/ci.sh:30`（38 targets）；40 个测试文件（doc20 §5） | §8 |
| 工具调用面 | `tools/replicationd/replicationd.cpp:325-433`；`tools/bustub-replica/main.cpp:236-300`（setter 调用）；`scripts/linux/rebuild_sql_replica.sh:52-96` | §6/§7 CLI |
| setter 调用文件计数 | 附录 B 的 grep（`test/` + `tools/` 按 setter 统计文件数；接收者含遗留 `ReplicatedWal`） | §1.2.2 / §6.2 |
| 逐 setter 接收者 / Start 后调用点 / 所有权细节 | `docs/整合/23_Phase5现状盘点.md` §0–§6（并行只读盘点：20 setter 全表、9 告警 + 11 无告警、18 处 `probe{0,port}`、Start 后 setter 至少 3 文件 10 调用点） | §1.2 / §6 的精确口径 |

## 附录 B：只读复现命令（本次盘点用）

```bash
# 1) 61 API / setter 清单
grep -nE "^\s*(void|auto) Set[A-Za-z0-9_]+" src/include/replication/tcp_transport.h
grep -nE "class ReplicaServer|ReplicaServer\(" src/include/replication/tcp_transport.h

# 2) 每个 setter 的调用文件数（表格 §1.2.2 的计数口径）
for s in SetWalStorage SetSnapshotStore SetStateMachine SetClusterPorts SetTransport SetAuthToken SetHardState SetMetrics SetHeartbeatMs; do
  echo -n "$s: "; grep -rl "\.$s(" test/recovery test/replica tools --include=*.cpp | wc -l
done

# 3) 层方向反证（应为 0）
grep -rn '#include "bustub_replica/' src/replication src/include/replication | wc -l
grep -rn '#include "replication/' src/bustub_replica src/include/bustub_replica | wc -l

# 4) 配置结构单一定义（Phase 5 后应为 1）
grep -rn "struct ReplicaConfig" src | wc -l

# 5) wire 常量（Phase 5 前后应不变）
grep -n "kMagic\|kProtocolVersion" src/replication/tcp_transport.cpp
grep -n "kReplicationVersion\|kProtocolVersion" src/include/replication/version.h

# 6) 现状哈希（Phase 5 起点应等于 R6_after / P0 后由 S1 重新冻结）
sha256sum src/include/replication/raft_node.h src/replication/raft_node.cpp \
          src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp

# 7) main.cpp / CI 现状
wc -l tools/bustub-replica/main.cpp scripts/linux/ci.sh
grep -n "TARGETS=" scripts/linux/ci.sh

# 8) 测试 GLOB（新增测试必须 reconfigure）
grep -n "GLOB_RECURSE BUSTUB_TEST_SOURCES" test/CMakeLists.txt

# 9) S6 的 61 API 静态验收（Phase 5 前可用；P0 后改用 verify_phase5.py）
python3 artifacts/ci/t16_s6/verify_s6.py . artifacts/ci/t16_s6/before
```

## 附录 C：术语与命名

| 术语 | 含义 |
|---|---|
| 内部化 | Phase 5 新代码只经 Builder/App 调用 setter；**旧公有 API 不删除、不私有化**（§6.2/§6.4） |
| 废弃候选 | 等价兼容别名，文档标记不推荐新代码；不删除、不加 `[[deprecated]]`（避免 CI 警告） |
| 兼容别名 | 转发到主 API 的旧入口（如 `SetWalFile` → `SetWalStorage`） |
| 基线 | `artifacts/ci/p5_s1_baseline/`：P0 后的文件哈希 + 61 API 文本 + CLI flag 集 |
| 回滚点 | `artifacts/rollback/p5_p0_before/`、`artifacts/ci/p5_sN_before/`、`artifacts/ci/p5_sN_after/`（文件快照 + SHA256，仓库无 git） |
| Composition Root | 唯一负责"new 出所有具体组件并接线"的位置：Phase 5 的 `ReplicaBuilder`（构造） + `ReplicaApp`（所有权/生命周期） |
| P0 | T09/T14 前置批次（独立于 Phase 5 主体，独立回滚） |
