# Phase 1–6 检查与剩余问题

> 时间：2026-11-26 初稿；**2026-11-27 20:40 按 Phase 4 最终状态回填**；**2026-11-28 02:40 按 Phase 5 完成状态回填**；
> **2026-11-28 11:17 按 Phase 6 完成状态回填（S7 全量验证收口）**。
> 当前可验证状态：**Phase 1–6 完成**（Phase 4 = RaftNode S4/S5/S6；Phase 5 = ReplicaConfig / ReplicaBuilder / ReplicaApp；
> Phase 6 = ObjectStore/LocalObjectStore + SnapshotArchiver + WAL 归档 + ReplicaArchiveService + 配置/Builder/App 接入 +
> PITR Python 工具链；**S3 仅编译期占位**）；
> Linux/WSL 全量 CI **16/16 阶段 PASS**；**50 个 CI target / 每构建 353 用例**（base/ASan/TSan/UBSan 四构建共 **1412 次执行，0 失败**）；
> TSan **0 races**、ASan/UBSan/Valgrind **0**；coverage **行 81.2%（6391/7875）/ 函数 95.0%（531/559）/ 分支 46.4%（5618/12096）**（Phase 5 为 83.7% 行 / 93.6% 函数 / 51.5% 分支）。
> Phase 4 证据见 [`20_Phase4完成报告.md`](20_Phase4完成报告.md)；Phase 5 证据见 [`24_Phase5完成报告.md`](24_Phase5完成报告.md)；
> Phase 6 证据见 [`28_Phase6完成报告.md`](28_Phase6完成报告.md)。

---

## 0. 结论

| Phase | 目标 | 状态 |
|---|---|---|
| 1 | `SqlReplicaService` Facade | ✅ 完成（依赖 `SqlStateMachinePort`） |
| 2 | `StorageEngine` Adapter | ✅ 完成（含 SQP3/SQP4 legacy 恢复） |
| 3 | `RaftTransport` / `ClientTransport` Port | ✅ 完成 |
| 4 | `StateMachineHost` | ✅ 完成 |
| 4 | `SnapshotService` | ✅ 完成（take/send/load/install-chunk 已抽出） |
| 4 | `RaftNode`（S1–S6） | ✅ 完成（2026-11-27 18:32；S4a/S4b + S5a–S5e + S6） |
| 5 | `ReplicaConfig` / `Builder` / `ReplicaApp` | ✅ 完成（2026-11-28 02:40；27 字段 / 14 阶段 Build / 生命周期 + main 76 行） |
| 6 | 对象存储 Port / 归档 / PITR | ✅ 完成（2026-11-28 10:25；`ObjectStore` + `LocalObjectStore` + `SnapshotArchiver` + `wal_archive` + `ReplicaArchiveService` + PITR Python 工具链；**S3 仅占位**；`SnapshotBackend` Port/后台归档线程/C++ `bustub-pitr` 未交付） |

**Phase 1–6 已完成。** 不能把系统称为"Ports & Adapters 全量重构完成"
（`SnapshotBackend` Port 未交付、`replicationd` 未迁移、指标注销句柄未做、对象存储指标缺失），
也不能声称生产级分布式 SQL 或"支持 S3/OSS / 自动备份 / 秒级 PITR"
（边界见 [`00_总纲.md`](00_总纲.md) §3 与 [`28_Phase6完成报告.md`](28_Phase6完成报告.md) §12）。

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

1. ~~`ServerSqlConsensus` 适配器仍在 `main.cpp`，没有单独 `ReplicaApp`（Phase 5）~~ →
   ✅ Phase 5 S4 已迁入 `ReplicaApp`（`replica_app.{h,cpp}`），main 中不再有该适配器；
2. `SqlReplicaService` 已依赖 `SqlStateMachinePort`，不再是具体类；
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
| 快照测试 | `SnapshotRestore*` / `FileSnapshotStreamsDatabase` 通过 |
| 全量 CI | ✅ |

### 潜在问题

1. **旧物理快照兼容性已修复**：新格式 `SQP5` + `DAT1`；旧 `SQP3`（内存）与 `SQP4`（文件）通过
   `RestoreLegacyDatabase` 恢复；`SQLS v2` 逻辑 dump fallback 保留；`LegacySqp3SnapshotRestores` 有单测；
2. `BusTubStorageEngine` 仍直接持有 `BusTubInstance`，但这是 Adapter 的合理边界；
3. `SnapshotFormatVersion()` 已到 5，文档 / 旧快照需要迁移说明；
4. 旧 `SQP4` 文件级端到端仍缺（见 §7.3）。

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
| Raft 核心只依赖 `RaftTransport` | ✅ |
| `TcpTransport` 实现 Port | ✅ |
| `RpcMetricsPort` 去掉 `dynamic_cast` | ✅ |
| InMemory / Faulty Proxy | ✅ |
| `ReplicatedWal` 依赖 Port | ✅ |
| sql-client / raftctl 依赖 `ClientTransport` | ✅ |
| 单测 | `transport_port_test` 4 个通过（在 CI TARGETS 内） |
| 全量 CI | ✅ |

### 潜在问题

1. `TcpTransport` 仍保留内部 `faults_` / `drop` 字段；`FaultyRaftTransport` 与它存在双份故障注入逻辑（兼容旧测试）；
2. `ReplicatedWal` 仍保留 `SetTcpTransport` 兼容方法；
3. `replication-demo`、`replicationd` 等工具仍有直接 `TcpTransport` 用法，未全部迁移；
4. `ClientTransport` 接口包含 `QueryStats`，仍是较宽的客户端接口。

---

## 4. Phase 4：StateMachineHost / SnapshotService / RaftNode

> 最终状态：**Phase 4 完成**。S4a/S4b + S5a–S5e + S6 全部落地，最终树 R6_after（2026-11-27 18:32），
> 全量 CI 14/14 PASS（19:51）。分步证据见 `artifacts/ci/t08_s4b`、`t10_s5a`、`t11_s5b`、`t12_s5c`、
> `t13_s5d`、`t14_s5e`、`t16_s6`；汇总见 [`20_Phase4完成报告.md`](20_Phase4完成报告.md)。

### 4.1 已完成：StateMachineHost

- `state_machine_host.h`（44 行）
- `state_machine_host.cpp`（60 行）
- 状态机锁集中；`ApplyCommitted` 用 `ApplyBatch`；Query/Snapshot/Restore 走 Host；删除 `state_machine_latch_`；
  单测 / 全量 CI ✅。

### 4.2 已完成：SnapshotService

- `src/include/replication/snapshot_service.h`（143 行）
- `src/replication/snapshot_service.cpp`（435 行）
- take / send / load / install-chunk 全部在 `SnapshotService`；stage 文件、chunk budget、每 peer 发送进度、
  快照指标随类迁移；`ReplicaServer::TakeSnapshot` 等只剩一行转发。
- 相关风险：`R-SNAP-01/02/03/04` 已修（T04），`R-SNAP-07` 回调锁上下文契约已写进
  `snapshot_service.h` 文件头；`R-SNAP-05/06/10` 仍开放（见 §7.3 与 doc20 §6）。

### 4.3 已完成：RaftNode（S4/S5/S6）

| 子步 | 内容 | 最终状态 |
|---|---|---|
| S1 | `RaftState` 单一真相化（删 4 个影子字段） | ✅ 旧字段 0 残留；读写全部在 `latch_` 内 |
| S2 | `raft_messages.h` + `RaftNode` 骨架 + 3 纯函数 | ✅（后续 S4/S5 扩展为完整实现） |
| S3 | 13 个快照死字段 / 恒 0 指标 / `SetMetrics` ABBA / 锁序文档化 | ✅（死字段删除、ratio 指标移除、SetMetrics 锁外注册、C15 契约落文件头） |
| S4a/S4b | `RaftCore` 聚合 + 所有权迁入 `RaftNode` | ✅（16:21；gdb 证明同一状态 / 同一把锁） |
| S5a | 观测 / 配置 / lease 方法迁移 | ✅（16:45，19 个方法） |
| S5b | 持久化 / commit / apply / 日志 GC / v1 安装 / 恢复迁移 | ✅（17:06，10 个方法） |
| S5c | follower 入站（Vote / AppendEntries / 降级收口） | ✅（17:20，token 级等价） |
| S5d | leader 循环 + 客户端路径 + Raft 线程启停 | ✅（17:44，7 个函数 token 级等价） |
| S5e | 删除 Facade 的 `raft_core_` 别名（19 个访问器/命令） | ✅（18:16；Facade `raft_core_` 访问 92 行 → 0） |
| S6 | 解散 `RaftCore`、删除 friend / 10 个死转发、61 API 定版 | ✅（18:32；`verify_s6.py` 27/27 PASS） |

最终体量：`raft_node.h` **599** 行 / `raft_node.cpp` **1557** 行；`tcp_transport.h` **660** 行 /
`tcp_transport.cpp` **2463** 行（S4b 前 `tcp_transport.cpp` 为 3613 行）。单锁 / 单状态 / 61 API 证据见 doc20 §3。

### 4.4 结论

Phase 4 完成：`StateMachineHost` ✅、`SnapshotService` ✅、`RaftNode` ✅（S4–S6）。
Phase 4 遗留的 T09/T14 已由 Phase 5 P0 收口（2026-11-27 22:57，8 文件冻结）；
Windows post-S6 已由 T18 复验（唯一 flake 是墙钟 benchmark R-WIN-02），测试层 sanitizer flake 已由 T17 修复，
但**不能**据此声称"零 flake / 全平台全绿"（Phase 5 Windows 仍有平台差异与 TSan 缺位，见 doc24 §8/§10）。

---

## 5. Phase 5：ReplicaConfig / Builder / ReplicaApp

### 状态：✅ 完成（2026-11-28 02:40；细节、验证数字、残余风险见 [`24_Phase5完成报告.md`](24_Phase5完成报告.md)）

最终形态（相对 Phase 4 最终树 R6_after）：

- **`ReplicaConfig`**：`src/include/replication/config.h` 扩为 **27 字段**（14 旧 + 13 新），全仓
  `struct ReplicaConfig` **仅 1 处定义**（不用 doc10 的 `replica_config.h`，避免 ODR/双配置源）；
  `ValidateConfig` 仍是唯一校验入口（`--check-config` 10 组 golden：2 合法 exit 0 / 8 非法 exit 2）。
- **`ReplicaBuilder`**：`src/include/bustub_replica/replica_builder.h` + `src/bustub_replica/replica_builder.cpp`
  （158 + 468 行）：`Build(config, error) -> unique_ptr<ReplicaApp>` 唯一构造入口；14 阶段固定顺序 +
  漏装配检测 + one-shot（重复 Build → `kAlreadyBuilt`）；`Build` 不 bind 端口、不启动线程；
  `WithOwnedRuntime()` 供工具层移交全部运行时组件。
- **`ReplicaApp`**：`src/include/bustub_replica/replica_app.h` + `src/bustub_replica/replica_app.cpp`
  （327 + 423 行）：composition root，拥有 server / WAL / 快照 / HardState / transport / HTTP / SQL 服务 /
  metrics；生命周期状态机 + 幂等 Stop/Shutdown + 失败逆序回滚 + `Run()` 三模式（one-shot/interactive/serve）；
  公有接口**无任何 `Set*` 配置 setter**；析构兜底关闭 R-TH-07 的 UAF 缺口。
- **`main.cpp`**：**430 → 76 行**，只做 parse → Build → Start → Run → 返回码；CLI 解析/默认路径/
  `--check-config` 下沉到 `tools/bustub-replica/options.{h,cpp}`（83 + 245 行）；15 个旧 flag 全保留
  （新增 `--check-config/--help/--version`）；`shutdown_and_fail` 删除，由 RAII 取代。

测试与门禁（Phase 5 交付）：

- `ci.sh TARGETS` **38 → 46**（+5 新测试 + `log_recovery_test` + `s4_lifecycle_regression_test` +
  `replica_sql_e2e_test`）；复制层测试文件 40 → **46**（`test/recovery` 32 + `test/replica` 14）。
- **24 个既有测试文件仍直接走 `ReplicaServer` 旧路径**（U8：Phase 5 零迁移；`ReplicaServer` 零改动）。
- 全量 CI **14/14 PASS**，46 target × 283 用例（四构建 1132 次执行，0 失败）；coverage
  **83.7% 行 / 93.6% 函数 / 51.5% 分支**；8 个 P5 新 target ×3 轮 24 运行 / 177 用例 0 失败。
- 进程级 3 节点 SQL e2e PASS（kill follower + 原目录重启 + 自动追平）；`verify_p4` 10/10、
  `verify_p5` 6/6；`/metrics` 60 指标名无漂移。
- Windows：reconfigure + 重建 97/97 步 0 error/0 warning；S7 首轮 44/46 target 全绿，4 例新测试失败
  （平台语义）→ **S7 后测试侧修复 + 2 target ×3 轮复验全绿**（未重跑 46 target 全量，见 doc24 §8）。

尚未做（Phase 6 或后续）：

- `replicationd` 未迁移到 `ReplicaApp`（doc22 §10.3 D3 决策 (a)；其既存生命周期缺口 R-P5-15 保留为 Phase 6 项）；
- `ObjectStore` Port（Phase 6）；
- 指标注销句柄（R-TH-08）、SQL RPC 版本协商、Windows TSan/全量复验。

---

## 6. Phase 6：对象存储 Port / 旁路归档 / PITR

### 状态：✅ 完成（2026-11-28 10:25；细节、验证数字、残余风险见 [`28_Phase6完成报告.md`](28_Phase6完成报告.md)）

最终形态（相对 Phase 5 最终树）：

- **`ObjectStore` Port**：`src/include/replication/object_store.h` / `object_store.cpp`（172 / 519 行）：
  `Put/PutFile/Get/GetFile/Exists/List/Delete` + `Kind()/Uri()`；统一 `bool + error`、不抛异常；
  错误四分类（`not found:` / `unsupported:` / `io error:` / `checksum mismatch:`）；URI/key 纯函数校验。
- **`LocalObjectStore`**：`src/include/replication/local_object_store.h` / `.cpp`（95 / 839 行）：
  `file://` 根目录、key 安全（拒绝 `..`/绝对路径/符号链接逃逸/Windows 设备名）、
  临时文件 → fsync → rename 原子发布（Windows `MoveFileExW` 重试）、1 MiB 流式 + CRC32、List/Exists/Delete。
- **`SnapshotArchiver`**：`src/include/replication/snapshot_archiver.h` / `.cpp`（223 / 1147 行）：
  快照代上传到 `<prefix>/snapshots/snap-<i>/{MANIFEST,state.bin,ARCHIVE_META}`；`ARCHIVE_META` 为提交标记；
  幂等 + 回读校验 + 损坏重传修复；`ListArchived`/`FetchGeneration`/`Verify`。**直接只读 `SnapshotStore` 目录**
  （计划中的 `SnapshotBackend` Port 未交付）。
- **`wal_archive`**：`src/include/replication/wal_archive.h` / `.cpp`（181 / 1167 行）：
  按 `WLS1` 段头 + 记录 `WALR` + 段头 CRC + 记录 CRC + 段连续性**严格校验**已封存段；
  manifest（段清单 + CRC32/SHA-256，原子写）；`ScanRecords`/`CopyTo`/`FetchFrom`/`ParseManifest`。
- **`ReplicaArchiveService`**：`src/include/bustub_replica/replica_archive_service.h` / `.cpp`（170 / 313 行）：
  快照 + WAL 归档编排、`ListSnapshots/ListWal/List`、`FetchSnapshot/FetchWal`；
  命名空间 `<prefix>/snapshots/...` 与 `<prefix>/wal/...`。
- **配置 / Builder / App 接入**：`ReplicaConfig` **27 → 28 字段**（+`archive_prefix`；`object_store_uri` 语义激活）；
  `ReplicaBuilder` 追加 `kObjectStore` + `BuildArchiveComponents`（两条装配路径共用）；
  `ReplicaApp` 持有 `owned_object_store_` + `archive_service_`，暴露 `HasArchives()/Archives()/ArchiveNow()`。
  **无后台线程/定时器/CLI 触发点**（只有显式 `ArchiveNow()`）。
- **PITR（Python 工具链）**：修复 `pitr_restore.sh`（217 行）/ `pitr_truncate_wal.py`（527 行）的
  **P0-1 `WLS1` 段头 magic、P0-2 快照 `snap-<N>/` 布局、P0-3 `hard_state`（HST1，term 不回退）**，
  并补 P1-1 精确 target / P1-3 CRC+连续性；新增 `pitr_test.py`（1114 行，**15 例 e2e**）与 CI `p6 pitr e2e` 阶段。
  **未交付** C++ `bustub-pitr` 工具 / `--target-time`；对象存储→本地仅有 C++ Fetch API（无 CLI）。
- **S3（仅占位）**：`BUSTUB_ENABLE_S3` 默认 OFF；`MakeS3ObjectStore("s3://...")` 返回 `nullptr` + `unsupported:`；
  `=ON` 只编译 `S3PlaceholderObjectStore`（全 I/O unsupported）；**不引入 SDK、不联网、不读凭据**。
- **测试/门禁**：`ci.sh TARGETS` **46 → 50**（+`object_store_test` 26 例、`snapshot_archiver_test` 6、
  `wal_archive_test` 19、`replica_archive_service_test` 16 = **67 例**；`replica_builder_test` 17 → 20）；
  `scripts/linux/verify_phase6.sh` 静态门禁（文件 / disk 25 / 61 API / S3 契约 / CI 接线）+ 动态验收；CI 14 → **16 阶段**。
- **数据面不变量**：disk 25 文件 25/25 sha256 不变、61 API 逐字不变、`main.cpp` 76 行、根/test/tools CMake 未改。

尚未做（Phase 7 候选，见 §9）：

- 自动归档链（后台线程/定时器/CLI 触发点）与对象存储指标；
- 真实 S3/OSS Adapter（需外部 SDK/凭据）；
- PITR 的 `--target-time`（段边界）、对象存储→本地的 CLI 封装；
- `replicationd` 迁移到 Builder 并运行归档服务；
- 归档 retention / GC 前归档钩子。

---

## 7. 跨 Phase 问题

### 7.1 必须修的兼容性

1. **旧 SQP3/SQP4 物理快照**：已接入 `RestoreLegacyDatabase`；SQP3 有单测，**SQP4 文件级端到端仍缺**。
2. **SQL RPC 无版本协商**：新旧 client/server 混跑可能解码失败；Raft peer 不受影响。
3. **SqlCommand v2 兼容已做**，但 v3 命令旧节点不识别，回滚不兼容。

### 7.2 架构问题（Phase 4 后已变化）

1. ~~`ReplicaServer` 仍是 God Object（~3.4k 行）~~ → **已拆解**：Raft 状态 / 算法 / 锁 / 线程在 `RaftNode`
   （599 + 1557 行），快照在 `SnapshotService`（143 + 435 行），状态机锁在 `StateMachineHost`（44 + 60 行）；
   Facade 只剩装配 / 网络 / SQL / 指标注册（`tcp_transport.cpp` 2463 行含 wire 编解码与客户端）。
2. ~~`SnapshotService` 缺失~~ → ✅ 完成。
3. ~~`RaftNode` 未抽出~~ → ✅ S4–S6 完成，全仓唯一 Raft 状态锁 `latch_`。
4. ~~`ReplicaConfig/Builder` 缺失，启动装配仍是 setter~~ → ✅ Phase 5 完成（**27 字段单一配置源** +
   **Builder 唯一构造入口** + **App composition root** + `main.cpp` **430 → 76 行**；`ReplicaServer` 零改动）。
5. ~~`ObjectStore` 缺失，对象存储仍是脚本级（Phase 6）~~ → ✅ Phase 6 完成（**`ObjectStore` Port + `LocalObjectStore`
   + `SnapshotArchiver` + `wal_archive` + `ReplicaArchiveService`**；S3 仅编译期占位；归档为旁路、数据面零改动）。
   仍未闭环：自动归档触发点、对象存储指标、`SnapshotBackend` Port、真实 S3 Adapter。

### 7.3 测试缺口与已知风险

- **Windows post-S6（T18，2026-11-27 20:37）**：构建 22/22+63/63+44/44 步 0 error、82 个测试 exe 全部重建；3 轮复验 39 target/181 用例 = R1 177/0/4、R2 176/1/4、R3 177/0/4；唯一 flake 是 `TcpAsyncBatchingBeatsSync` 墙钟 benchmark（孤立 repeat10 = 9/10），确定性断言始终通过；
- 无 `StateMachineHost` 专项并发测试（现由全量 / TSan 覆盖间接验证）；
- `FaultyRaftTransport` 与真实 Raft 的集成测试偏少（现有单测 + fault_injection 覆盖）；
- 旧 SQP3 有单测；旧 SQP4 文件级端到端仍缺；
- ~~无真实集群 PITR 端到端演练~~ → ✅ **Phase 6 已有真实格式 PITR e2e**：`pitr_test.py` 15 例
  （真实 `WLS1` 段 + `snap-<N>` 归档 + 恢复节点 query），进入 CI `p6 pitr e2e` 阶段；
  **仍缺**：对象存储→本地的 CLI 一键恢复、`--target-time`、多节点/跨节点一致时间点；
- ~~无对象存储上传/下载恢复测试~~ → ✅ **Phase 6 已覆盖**：4 个新 target 67 例
  （`object_store_test` 26 / `snapshot_archiver_test` 6 / `wal_archive_test` 19 / `replica_archive_service_test` 16）、
  含真实 `WalLog` 段交叉、篡改/半截/CRC/幂等/往返；**仍缺**真实 S3（无 SDK/凭据）与对象存储指标；
- 大 DB / 大事务压测不足；
- ✅ **T09/T14 已由 Phase 5 P0 收口**（2026-11-27 22:57；8 文件冻结 `T09_T14_post.sha256`，S1/S7 双层哈希复核，
  见 doc24 §2.2/§10.2）；`R-SNAP-10` / `R-INV-06` / `R-INV-09` / `R-INV-11..15` 不再按"未修"登记；
- sanitizer 阶段 flake 已由 T17 修复（2026-11-27 20:30：测试替身计数原子化 + `WaitUntil` 断言；build-tsan 80 次迭代 0 warning / 0 失败）；原因为 `raft_p0_regression_test` 断言窗口、`replication_concurrency_test`
  选举超时；S6 前后 3 次 full CI 各 1 红，run4 全绿，codegen A/B 已排除 S6 引入）；
- ✅ `ci.sh TARGETS` 已从 38 → **46**（Phase 5）→ **50**（Phase 6 +4 个对象存储/归档测试）；
- **Windows（Phase 5，S7）**：首轮 44/46 target 全绿，4 个新测试用例因平台语义失败（`SO_REUSEADDR` 双 bind、
  Shutdown 等 3000 ms socket 超时）→ S7 后测试侧修复，2 target ×3 轮全绿；**未重跑 46 target 全量**，且
  Windows 无 TSan（见 doc24 §8/§10）；
- `multi_node_test.LeaderNoopCommitsBeforeRead` 曾在 quick CI 偶发一次 no-op 超时，重跑/全量通过；需继续观察。
- **Phase 6 Windows（S7，2026-11-28）**：reconfigure + 重建 **97/97 步 0 error/0 warning**，50/50 test exe；
  运行 **318 用例 = 309 passed / 7 skipped / 2 failed**；`snapshot_archiver_test` 复跑 2/2 轮全绿（Windows rename 瞬时
  flake），`replica_sql_e2e_test` 3 轮仅 1 绿（**Windows 3 节点 SQL e2e 不稳定**，既有平台敏感项）；PITR e2e 仅 POSIX，
  Windows 无 TSan（见 28 §11）。
- **Phase 6 新增缺口**：归档无自动触发（无后台线程/CLI flag）、无对象存储指标（仍 60 个名称）、
  `SnapshotBackend` Port 未交付、对象存储 PITR 无 CLI、无 `--target-time`、快照 2 代无 retention、
  `replicationd` 未迁移且不归档（见 28 §12）。

---

## 8. 当前可复现验证（2026-11-28 11:19，Phase 6 最终树）

| 项 | 结果 |
|---|---|
| 复制层测试文件 | **50 个**（`test/replica` 18 + `test/recovery` 32） |
| `ci.sh TARGETS` | **50 个**（Phase 5 的 46 + 4 个对象存储/归档测试，0 删除 0 重复） |
| 全量 CI 用例 | 每构建 **353** 个（base/ASan/TSan/UBSan 四构建 = **1412 次执行，0 失败**） |
| 全量 CI | **16/16 阶段 PASS**（第 3 轮清洁跑 430 s；首轮冷构建 1303 s；首轮 1 例 watchdog 争用 flake + 第 2 轮 1 例 ASan 时序 flake，均隔离复验 PASS，见 28 §10.1） |
| TSan | 0 races |
| ASan / UBSan / Valgrind | 0 / 0 / 0 error（Valgrind 0 leak） |
| coverage | **行 81.2%（6391/7875）/ 函数 95.0%（531/559）/ 分支 46.4%（5618/12096）**（Phase 5 基线 83.7% 行 / 93.6% 函数 / 51.5% 分支；门槛判定见 28 §10.3） |
| Phase 6 新 target | 4 个 / **67 例**（object_store 26、snapshot_archiver 6、wal_archive 19、replica_archive_service 16） |
| 全量 quick CI | **9/9 阶段**（新增 `p6 static gate` + `p6 pitr e2e`） |
| PITR e2e | **15/15 PASS**（真实 `WLS1` 段 + `snap-<N>` 归档 + 恢复节点 query） |
| 静态门禁 | `scripts/linux/verify_phase6.sh --static-only` → **PASS（4 组 / 7 条断言）**：20 文件 / disk 25 / 61 API / S3 契约 / CI 接线 |
| 3 节点 SQL e2e | PASS（kill follower → 原目录重启 → `last_applied=4 ≥ max_commit=4`；healthz 3/3 200） |
| 运维脚本 | `verify_p4.sh` 10/10；`verify_p5.sh` 6/6；`verify_backup.sh` PASS |
| `/metrics` 指标名 | 注册集与 Phase 5 一致（**未新增对象存储指标**；e2e 抓取 64 个 serie 名称逐名一致） |
| Windows | reconfigure + 重建 **97/97 步 0 error/0 warning**，50/50 test exe；运行 **318 用例 = 309 passed / 7 skipped / 2 failed**；`snapshot_archiver_test` 复跑 2/2 轮绿（flake）、`replica_sql_e2e_test` 3 轮 1 绿（Windows e2e 不稳） |
| 在线备份 | `verify_backup.sh` PASS |
| 分层检查 | `[layers] ok` |
| 文档检查 | `python3 scripts/lint_docs.py` PASS（**66 个文件**） |

---

## 9. 下一步建议（按顺序）

1. **Phase 6 收口登记**：本文件 + [`28_Phase6完成报告.md`](28_Phase6完成报告.md) 已回填；`00_总纲`/`25`/`26`/`27`
   同步回填；门禁 `scripts/linux/verify_phase6.sh` 已进 CI。
2. **归档链闭环（最高优先级）**：给 `bustub-replica` 加归档触发点（启动后/定时/`--archive-now`），
   或迁移 `replicationd` 到 Builder 并运行归档服务；补对象存储指标（上传/失败/延迟/落后量）。
3. **真实 S3/OSS Adapter（可选）**：外部 SDK + 凭据链 + 分页/Multipart/重试；无 SDK 时保持当前占位口径。
4. **PITR 增强**：对象存储→本地 CLI 封装（现只有 C++ API）、`--target-time`（段边界）、
   跨节点一致时间点（需额外设计）；长期把 Python 截断器收敛到 C++ 以减少格式漂移。
5. **Windows 稳定性**：`replica_sql_e2e_test` 3 轮 1 绿需定位（端口/超时/负载）；补 PITR e2e 的 Windows 可行性评估。
6. **CI 稳定性/时长**：50 target × 4 套 sanitizer/coverage 使 full CI 继续变长（见 28 §12）；评估分片/变化模块策略。
7. **兼容性**：接回 SQP4 文件级端到端；SQL RPC 版本协商；`replicationd` 迁移到 `ReplicaApp`（含 R-P5-15）。
8. **覆盖率**：`src/bustub_replica` 新代码加分支/函数观察项（28 §10.3 只报 `src/replication`）。

---

## 10. 诚实状态

> **Phase 1–6 完成；S3 仅编译期占位。**
> 系统可运行、Linux/WSL 全量 CI 通过、61 API 兼容、单锁 / 单状态成立、Phase 5 装配层收口完成、
> Phase 6 对象存储旁路能力 + PITR 本地精确恢复落地；但**不能**称为"Ports & Adapters 全量重构完成"或
> "生产级分布式 SQL"；**不能**声称"支持 S3/OSS / 自动备份 / 秒级 PITR / 全平台全绿"：
> `SnapshotBackend` Port 未交付、归档无自动触发点、无对象存储指标、`replicationd` 未迁移且不归档、
> Windows e2e 不稳且无 PITR e2e/TSan、CI 时长超预算、PITR 无 `--target-time`/对象存储 CLI。
> 残余风险与回滚点详见 [`28_Phase6完成报告.md`](28_Phase6完成报告.md) §12/§13；Phase 4/5 历史边界见
> [`20_Phase4完成报告.md`](20_Phase4完成报告.md) §6 与 [`24_Phase5完成报告.md`](24_Phase5完成报告.md) §10。
