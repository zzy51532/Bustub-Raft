# 16 Phase 1–4 修改文件清单（对照 R0_20261127）

> 统计时间：**2026-11-27 08:22（Asia/Shanghai）**。本文是 08:22 的只读快照；Phase 4 完成后的最终状态见 §0.0，正文的 SHA256 / 行数 / "Phase 4 部分完成 / RaftNode S4/S5 未开始" 等结论均为该时点快照；最终行数（599/1557/660/2463）、61 API、单锁 / 单状态与测试 / coverage 数字见 §0.0。
> 方式：**只读统计**——只做 SHA256/字节数/mtime 读取与内容 grep，**没有修改任何源码、构建配置或 `build/`**，也没有执行构建或测试（`build/` 未触碰）。本次唯一新增的文件就是本文档本身。
> 基线：`artifacts/rollback/R0_20261127/MANIFEST.md`（2026-11-27 00:21–00:22 创建，11 个源文件副本 + MANIFEST）。
> 口径：本文的 **Phase = `09/10/11` 文档的 Ports & Adapters 阶段编号**（P1 SqlReplicaService / P2 StorageEngine / P3 Transport Port / P4 StateMachineHost + SnapshotService + RaftNode）；与 `07_Step1-4具体实施方案.md` 的 **Step 1–4**（控制面/事务面/数据面/日志面）不是同一个编号轴。两套编号在 §3.2 与 §8 做了区分。

---

## 0.0 Phase 4 最终状态回填（2026-11-27 20:40）

> 本文写于 Phase 4 执行前（2026-11-27 08:22），正文的"现状 / 未完成 / NO-GO"均为**当时快照**，不再是当前状态。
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

> **对本文的直接影响**：本文是 08:22 的只读快照。此后 T04–T06、T05T、BL 与 S4a–S6 全部落地，
> 正文中"R0 后只有 4 个文件变化 / Phase 4 部分完成 / RaftNode S4/S5 未开始 / 171 用例 / 79.0% coverage"
> 等数字均已过时。最终口径：**Phase 4 完成**、四文件 599/1557/660/2463 行、**61 API 不变**、
> **38 target / 213 用例 / 14 阶段 CI PASS / coverage 79.9%（4264/5335）/ 92.0%（389/423）**。
> 变更文件范围从"R0 后 4 个"扩展为"R0 → R6_after 的 4 个源码文件分 7 步演进 + T04–T06/T05T 的 16 路径"。
>
> **B1–B10 最终状态**（相对 §10.1 的 08:22 快照）：
>
> | ID | 最终状态 | 说明 |
> |---|---|---|
> | B1 | ✅ 关闭 | 死字段删除、恒 0 ratio 指标移除、`SetMetrics` 锁外注册；S4–S6 保持 |
> | B2 | ✅ 关闭 | 纯函数接线；客户端消息迁入 `client_messages.h`（T06）；`raft_node.h` 不依赖 `tcp_transport.h` |
> | B3 | 🟨 部分 | `ci.sh` 38 target；`log_recovery_test`、`s4_lifecycle_regression_test` 仍不在 CI；P0-2 无定向回归 |
> | B4 | ✅ 关闭 | T04：`on_higher_term` 返回 bool、`adopt_leader` 失败写 `reply.term`；S5b/S6 迁移保持 |
> | B5 | 🟨 已决策 | 方案 A 接受 `log_append_latch_` 覆盖 append+fsync（Propose 串行化）；无吞吐基准，Phase 5/6 复核 |
> | B6 | ✅ 关闭 | T05：`lifecycle_latch_`、`stopping_`、幂等 Start/Stop/Shutdown；线程所有权归 `RaftNode` |
> | B7 | 🟨 部分 | R-SNAP-01/02/03/04、R-INV-08 已修；R-SNAP-07 契约落地；R-SNAP-05/06/10、R-INV-06/09 仍开放（T09 未执行） |
> | B8 | ✅ 关闭 | R0b（226 文件）+ R3_after（227 文件 + patches）+ 每步 4 文件 before/after；仍按约定不使用 git |
> | B9 | ✅ 关闭 | T17/T17F：Windows `SaveFromFile` 只读句柄 + `snapshot_state_test` 每进程临时目录；并发 A/B 30/30 |
> | B10 | 🟨 大部分 | 本次 00/11–20 回填；12–19 正文保留当时快照，以各篇 §0.0 为准 |
>
> §10.2 的 G6（客户端结构体未迁）与 G7（RaftNode 未拆）→ **✅ 关闭**；其余 G1–G5、G8–G10 仍按原登记。

## 0. 结论摘要（先看这 6 条）

1. **R0 之后真正变化的只有 4 个文件**：`tcp_transport.h`、`tcp_transport.cpp`、`snapshot_service.h`、`snapshot_service.cpp`；其余 7 个 R0 文件 SHA256 与 MANIFEST 逐字节一致。
2. **R0 后没有新增文件、没有删除文件**。全仓库（排除 `build/`、`third_party/`）按 mtime 扫描，晚于 MANIFEST（00:22:03）的文件只有上述 4 个。
3. 这 4 个变化文件**都在 R0 覆盖范围内**，因此可按 MANIFEST §3 精确回滚；变化内容是 Phase 4 的 3 组收口补丁（R-SNAP-01 / R-INV-08 / LK15-01），行为变化集中在 `tcp_transport.{h,cpp}` 的 4 处（§1.3）。
4. **R0 只覆盖 11 个文件**：Phase 1–3 的全部新增文件、Phase 4 的 `raft_messages.h` + 3 个新测试 + 4 篇文档都不在备份内 → 回滚缺口见 **§9**（17 个新增代码/测试文件 + 4 篇文档 + 8 个被修改文件未覆盖）。
5. **Phase 1–3 按 `11_Phase1-6检查与剩余问题.md` 的审计口径为完成**（遗留项见 §10）；**Phase 4 仍为“部分完成”**：`StateMachineHost` ✅、`SnapshotService` ✅（R0 后补齐 install 互斥）、`RaftNode` ❌（只有 S2 骨架 + 纯函数，S4/S5 未开始）。
6. Phase 1–4 的**本体源文件内 0 处 `TODO/FIXME/XXX/HACK/TBD` 字面标记**；未完成项全部以“文档阻塞项”形式存在（doc14 §8 的 B1–B10、doc15 §7 的 C15-1~10、doc12 的 S3–S6），逐项现状见 §10。

---

## 1. R0 基线 SHA256 对账

### 1.1 方法

1. 读 MANIFEST §2 的 11 行（仓库相对路径 / 字节数 / SHA256）；
2. 对当前工作区 11 个路径重新计算 `sha256sum` + `stat`（字节数、mtime）；
3. 以 MANIFEST.md 的 mtime（`2026-11-27 00:22:03`）为界，对任务指定的 13 个扫描目录做 `find -newer`，再扩大到全仓库（排除 `build/`、`third_party/`）复核是否还有 R0 后新增/修改；
4. 仓库**不是 git 仓库**（`git rev-parse` → `not a git repository`），所以“修改”只能由 R0 哈希 + mtime 判定，无法给出逐行 diff 的历史归属。

### 1.2 11 文件对账表

> R0 哈希取前 16 位（完整 64 位值见 MANIFEST §2）；当前列同格式。结论列：**一致** = 与 R0 逐字节相同；**已修改** = SHA256 不同。

| # | 仓库相对路径 | R0 字节 → 当前字节 | R0 哈希（前 16） | 当前哈希（前 16） | 结论 |
|---|---|---|---|---|---|
| 1 | `src/include/replication/tcp_transport.h` | 26864 → **29339** | `a9f5256a84206f70` | `3c7922105b7e74ba` | **已修改** |
| 2 | `src/include/replication/raft_node.h` | 7383 → 7383 | `fa87a9a24487e837` | `fa87a9a24487e837` | 一致 |
| 3 | `src/include/replication/raft_state.h` | 2950 → 2950 | `54f61c16afc447e3` | `54f61c16afc447e3` | 一致 |
| 4 | `src/include/replication/snapshot_service.h` | 3594 → **4136** | `ae132f3edb847824` | `69b7ddc09cc72e40` | **已修改** |
| 5 | `src/include/replication/state_machine_host.h` | 1442 → 1442 | `33c0b463ed4af7a6` | `33c0b463ed4af7a6` | 一致 |
| 6 | `src/replication/tcp_transport.cpp` | 126243 → **129544** | `3b89d2597e7e2f88` | `9f664909bf18412d` | **已修改** |
| 7 | `src/replication/raft_node.cpp` | 4848 → 4848 | `7945c25447001c0b` | `7945c25447001c0b` | 一致 |
| 8 | `src/replication/snapshot_service.cpp` | 12779 → **13636** | `20bb925e626e2879` | `d87b827ba16f97f6` | **已修改** |
| 9 | `src/replication/state_machine_host.cpp` | 1811 → 1811 | `22eae658f0891f68` | `22eae658f0891f68` | 一致 |
| 10 | `src/replication/CMakeLists.txt` | 474 → 474 | `61d73da7c7cb4e46` | `61d73da7c7cb4e46` | 一致 |
| 11 | `scripts/linux/ci.sh` | 9257 → 9257 | `0c45d61c04cdddae` | `0c45d61c04cdddae` | 一致 |

**汇总：11 个文件中 4 个已修改、7 个逐字节一致；R0 快照内 11 个副本全部仍存在（无删除）。**

### 1.3 4 个变化文件的具体差异（R0 → 当前）

> 行数统计来自 `git diff --no-index --numstat`（仅用于统计，不创建 git 仓库）。

| 文件 | 新增/删除行 | 变化内容 | 对应收口项 |
|---|---|---|---|
| `src/include/replication/tcp_transport.h` | +42 / −5 | 新增 `std::mutex apply_mutex_` 成员；补充 `apply_latch_` / `apply_mutex_` / `last_applied_` 的锁序契约注释；补充 `InstallSnapshot` / `InstallSnapshotChunk` 的 R-SNAP-01 契约注释 | R-INV-08、R-SNAP-01、B6 锁契约 |
| `src/replication/tcp_transport.cpp` | +44 / −7 | ① `install_base` lambda 里 `commit_index_/persisted_index_/last_applied_/wal_base_index_` 由直接赋值改为 `std::max` 单调前进；② `ApplyCommitted()` 增加 `std::scoped_lock apply_serial(apply_mutex_)`；③ `InstallSnapshotChunk()` 增加 `std::scoped_lock apply_lock(apply_latch_)`；④ `SetMetrics()` 先在 `latch_` 内复制 `cluster_ports_`，**释放后再 Register***（消除 registry→latch_ 的 ABBA） | R-SNAP-01、R-INV-08、LK15-01（doc15 §6.3） |
| `src/include/replication/snapshot_service.h` | +8 / −0 | `InstallChunk()` 增加“调用方必须持有 `apply_latch_`、不得持 `snapshot_stage_latch_` 反向取锁”的契约注释 | R-SNAP-01，**纯注释** |
| `src/replication/snapshot_service.cpp` | +8 / −0 | `InstallChunk()` 内两段 R-SNAP-01 临界区注释（SaveFromFile→RestoreFromFile→install_base→SetPosition 必须同一临界区） | R-SNAP-01，**纯注释** |

**结论：R0 后的行为变化只有 `tcp_transport.{h,cpp}` 的 4 处（① `install_base` 单调化；② `InstallSnapshotChunk` 加 `apply_latch_`；③ `ApplyCommitted` 加 `apply_mutex_` 串行化，并新增该成员；④ `SetMetrics` 锁外注册）；`snapshot_service.{h,cpp}` 仅加注释，行为未变。**
当前完整 SHA256（供复核）：

```text
3c7922105b7e74ba6569090e1b8027423d9e4b31e9e0c27a8a6e35ae7eaf40c4  src/include/replication/tcp_transport.h
9f664909bf18412d027642cf35c41ae4cc5e0fad6deb693e40adf9c0d5bdb6bb  src/replication/tcp_transport.cpp
69b7ddc09cc72e401bfa4910681a006648a869c6bb93ae7f89c11d4933098517  src/include/replication/snapshot_service.h
d87b827ba16f97f696607cfc29f4e5030ec9e05fb7c473c2adf131c1a8cb5791  src/replication/snapshot_service.cpp
```

### 1.4 时间线（用于判断“R0 前修了什么 / R0 后修了什么”）

```text
2026-11-26 22:43–23:05  doc14 只读审核（当时 tcp_transport.h=26636、cpp=125966、p0 回归 2 例）
2026-11-26 23:08        docs/整合/14_Phase4已完模块审核.md 落盘（B1–B10 阻塞项）
2026-11-26 23:35 / 23:48 tcp_transport.h / .cpp 收口更新（R0 记录 26864 / 126243：
                         13 个快照死字段已删、纯函数已接线、SetMetrics ABBA 仍在、apply_mutex_ 未加）
2026-11-26 23:40        test/replica/raft_p0_regression_test.cpp 从 2 例扩到 6 例
2026-11-26 23:56        scripts/linux/ci.sh 纳入 5 个 Phase 新测试 target（共 38 个）
2026-11-27 00:19        docs/整合/15_Raft锁序与线程契约.md 落盘（C15-1~10）
2026-11-27 00:21–00:22  **R0_20261127 基线创建**（11 文件 + MANIFEST）
2026-11-27 00:47–00:48  4 文件收口补丁（R-SNAP-01 / R-INV-08 / LK15-01，见 §1.3）
2026-11-27 08:22        本次只读统计（上述 4 文件之后再无任何变化）
```

> 由此，doc14 §8 的 B1/B2/B3/B6 的一部分已在 **R0 前**修掉（死字段、纯函数接线、CI target、锁注释），B1 的 `SetMetrics` ABBA 与 B7 的 R-SNAP-01/R-INV-08/install_base 单调化在 **R0 后**修掉；doc14/doc15 文档本身没有随代码更新（见 §10 B10）。

### 1.5 R0 未变化 7 文件（可用于交叉验证环境未漂移）

`raft_node.h`、`raft_state.h`、`state_machine_host.h`、`raft_node.cpp`、`state_machine_host.cpp`、`src/replication/CMakeLists.txt`、`scripts/linux/ci.sh` —— 与 MANIFEST §3.3 的 `sha256sum -c` 全部 `OK`。

### 1.6 本次核对的限制（如实说明）

- **未构建、未跑测试**：本任务要求只读，`build/` 未触碰，因此 §1.3 的 4 处改动“能否编译 / 回归是否全绿”未由本次核对证明；建议在允许动构建环境时补跑 `raft_node_test`、`raft_state_test`、`raft_p0_regression_test`、`chunked_snapshot_test`、`snapshot_state_test`、`metrics_test`。
- 无 git 仓库，R0 未覆盖文件无法用哈希证明其“Phase 1–4 期间相对更早基线”的改动，只能按 mtime + 文档登记交叉判定。
- `test/recovery` 中 6 个文件在 16:40 被同批触达，但无基线可 diff，归属未确证（§6.2）。

---

## 2. Phase 1：SqlReplicaService Facade

> 依据：`docs/整合/11_Phase1-6检查与剩余问题.md` §1、`docs/整合/08_项目修改清单_Step1-3.md` §1.5。状态：**✅ 完成**（依赖 `SqlStateMachinePort`）。

| 文件（仓库相对路径） | 新增/修改 | 类别 | 用途 | 未完成 TODO / 现状 |
|---|---|---|---|---|
| `src/include/bustub_replica/sql_replica_service.h` | 新增 (16:40) | 源码 | `SqlConsensusPort` + `SqlReplicaOptions/Metrics` + `SqlReplicaService` 声明；只依赖窄接口，不持有 `ReplicaServer` | 无代码 TODO。doc11 §1 遗留 #2“依赖具体 `SqlCommandStateMachine`”**已解决**：构造函数签名是 `SqlStateMachinePort *`（见该文件第 57 行） |
| `src/bustub_replica/sql_replica_service.cpp` | 新增 (16:40) | 源码 | 从 `main.cpp` 抽出的 SQL handler：读策略（leader ReadIndex/stale/follower+`min_apply_index`）、BEGIN/DML/COMMIT/ABORT、session、TXN 状态查询、fence、propose、SQL 指标 | 无代码 TODO。遗留：SQL RPC 无版本协商（§10 G2） |
| `src/include/bustub_replica/sql_state_machine_port.h` | 新增 (16:40) | 源码 | Phase 1 的窄接口：`Fenced/FenceReason/TxnStatus/BeginSession/.../ExecuteLeaderSql/ExecuteLocalSql`，让 service 可注入 Fake | 无 TODO |
| `src/bustub_replica/CMakeLists.txt` | 修改 (15:37) | 构建 | 把 `bus_tub_storage_engine.cpp` + `sql_replica_service.cpp` 加进 `bustub_replica` 库（Phase 1/2 共用） | 无 TODO |
| `tools/bustub-replica/main.cpp` | 修改 (16:06) | 源码（工具） | `ServerSqlConsensus` 适配器 + `SqlReplicaService` 装配 + `SetSqlHandler` 一行转发；删掉原 ~350 行 handler lambda | 无代码 TODO。doc11 §1 遗留 #1 **仍在**：`ServerSqlConsensus` 还在 `main.cpp:113`（Phase 5 `ReplicaApp` 目标，§10 G1） |
| `test/replica/sql_replica_service_test.cpp` | 新增 (16:40) | 测试 | 2 个用例：正常 DDL/INSERT/SELECT、not leader | 无 TODO；2/2 用例，Phase 5 计划的 `replica_facade_test` **尚未创建**（doc12 §5.1，§10 G8） |

**Phase 1 小结：6 个文件（4 新增 / 2 修改）；完成度 ✅；遗留 2 项（ServerSqlConsensus、SQL RPC 版本协商），均不阻塞 Phase 4。**

---

## 3. Phase 2：StorageEngine Adapter

> 依据：doc11 §2、doc08 §1.4b。状态：**✅ 完成**（含 SQP3/SQP4 legacy 恢复；state machine 不再 include catalog/table_heap/index）。

### 3.1 Phase 2 本体

| 文件 | 新增/修改 | 类别 | 用途 | 未完成 TODO / 现状 |
|---|---|---|---|---|
| `src/include/bustub_replica/storage_engine.h` | 新增 (15:47) | 源码 | `SqlExecResult` + `StorageEngine` Port（执行 SQL / 显式事务 / 物理数据库快照） | 无 TODO |
| `src/include/bustub_replica/bus_tub_storage_engine.h` | 新增 (15:45) | 源码 | `BusTubStorageEngine` Adapter 声明（持有 `BusTubInstance`） | 无 TODO |
| `src/bustub_replica/bus_tub_storage_engine.cpp` | 新增 (15:46) | 源码 | 执行 SQL、显式事务 map、`BeginAt/CommitAt/Abort`、`ActiveTxnIds`、`DAT1` 物理快照（catalog+DB） | 无代码 TODO。遗留：旧 `SQP4`（文件物理快照）**无文件级端到端用例**（doc11 §7.1；当前只有 `LegacySqp3SnapshotRestores`，`test/replica/sql_state_machine_test.cpp:260`，§10 G3） |
| `src/include/bustub_replica/sql_state_machine.h` | 修改 (16:40) | 源码 | 增加 `storage_`；`SqlExecutionResult` 改为 `SqlExecResult` 别名；移除 `txns_/db_` 与 BusTub 存储 include | 无 TODO |
| `src/bustub_replica/sql_state_machine.cpp` | 修改 (16:39) | 源码 | 执行/事务/物理快照全走 `StorageEngine`；快照元数据 SQP5；SQP3/SQP4 legacy 恢复 | 无代码 TODO。`sql_state_machine.cpp` include 只剩 `bus_tub_storage_engine.h` + replication 头（已无 catalog/table_heap/index/checkpoint），与 doc11 结论一致 |
| `test/replica/sql_state_machine_test.cpp` | 修改 (16:39) | 测试 | 状态机测试：事务/fence/物理快照/流式/去重/状态 + legacy SQP3 | 17 个用例（doc11 记 16，当前多 1 个 `LegacySqp3SnapshotRestores`）；无 TODO |

### 3.2 前置数据面（Step 1–3，**不属于 Phase 2 本体**，但被 Phase 2 的快照/事务路径依赖）

> 依据：doc08 §1.1–1.4。这些文件是 Step 1–3（控制面/事务面/数据面）改动；扫描任务点名了 `src/catalog`、`src/storage`、`src/concurrency`，故完整登记在此，便于和 Phase 编号区分。

| 文件 | 新增/修改 | 类别 | 用途 | 未完成 TODO / 现状 |
|---|---|---|---|---|
| `src/include/catalog/catalog.h` | 修改 (08:20) | 源码 | 声明 `SerializeCheckpoint/RestoreCheckpoint`（CAT1 物理快照 API） | 文件内 2 处 `TODO(Kyle)/TODO(chi)` 是**上游 BusTub 原始 TODO**，与 Phase 改造无关 |
| `src/catalog/catalog_checkpoint.cpp` | 新增 (09:48) | 源码 | `CAT1` 表/列/root page、索引 name/key attrs/header page 的序列化与恢复 | 无 TODO |
| `src/catalog/CMakeLists.txt` | 修改 (08:19) | 构建 | 加入 `catalog_checkpoint.cpp` | 无 TODO |
| `src/include/storage/table/table_heap.h` | 修改 (08:18) | 源码 | 新增 `TableHeap(bpm, first_page_id)` 构造（checkpoint 重开表） | 无 TODO |
| `src/storage/table/table_heap.cpp` | 修改 (08:24) | 源码 | 沿 root page 遍历恢复 first/last page，支持表脱离 Catalog 重开 | 无 TODO |
| `src/include/storage/index/b_plus_tree.h` | 修改 (09:47) | 源码 | `init_empty` 参数、`GetHeaderPageId`（索引 root 重开） | 无 TODO |
| `src/storage/index/b_plus_tree.cpp` | 修改 (09:47) | 源码 | 构造时可保留 header 中 root page id | 无 TODO |
| `src/include/storage/index/b_plus_tree_index.h` | 修改 (09:00) | 源码 | header-page 构造、`GetHeaderPageId` | 无 TODO |
| `src/storage/index/b_plus_tree_index.cpp` | 修改 (09:49) | 源码 | header 重开构造；新建路径仍 `init_empty=true` | 无 TODO |
| `src/include/concurrency/transaction_manager.h` | 修改 (08:05) | 源码 | `BeginAt(read_ts)`、`CommitAt(txn, commit_ts)` 显式时间戳事务入口 | 无 TODO |
| `src/concurrency/transaction_manager.cpp` | 修改 (08:04) | 源码 | Commit 改为先 WAL 多数派、后发布 commit_ts；失败回滚；`commit_ts <= read_ts` abort | 无 TODO |
| `src/include/replication/wal_entry.h` | 修改 (08:05) | 源码 | `WalEntry` 增加 `int index`（仅内存元数据，不进 WAL/网络格式） | 无 TODO |
| `src/include/replication/wal_log.h` | 修改 (10:01) | 源码 | `archive_dir_/SetArchiveDir`（WAL GC 归档路径） | 无 TODO |
| `src/replication/wal_log.cpp` | 修改 (10:34) | 源码 | GC 前复制旧段；归档/删除失败不推进 `base_index`、不删段 | 无 TODO |
| `src/include/replication/snapshot_store.h` | 修改 (10:49) | 源码 | `SaveFromFile/LatestStatePath`（文件流式快照发布） | 无代码 TODO；**Windows 已知红测根因在此文件**（`snapshot_store.cpp` 用 `fopen(...,"rb")` 后 `SyncFile`，`_commit` 对只读句柄 EBADF；见 §10 B9） |
| `src/replication/snapshot_store.cpp` | 修改 (10:50) | 源码 | 文件流式复制、增量 CRC、MANIFEST、原子 rename | 同上；该文件在 Phase 4 期间未再修改 |
| `src/include/replication/state_machine.h` | 修改 (10:48) | 源码 | 增加可选 `SerializeToFile/RestoreFromFile` 默认实现 | 无 TODO |
| `src/include/bustub_replica/sql_command.h` | 修改 (09:22) | 源码 | 命令 v3：`txn_op/txn_id/client_id` | 无 TODO；v3 旧节点不识别（回滚兼容性见 §10） |
| `src/bustub_replica/sql_command.cpp` | 修改 (10:34) | 源码 | v3 编解码 + v2 兼容 Decode | 无 TODO |
| `test/replica/sql_command_test.cpp` | 修改 (10:33) | 测试 | 5 个命令用例（含 v2 兼容） | 无 TODO |
| `test/recovery/log_replication_test.cpp` | 修改 (16:40) | 测试 | commit 无 quorum 由 throw 改为 `EXPECT_FALSE + ABORTED`（Step 1 语义） | 无 TODO |

**Phase 2 小结：本体 6 个文件（3 新增 / 3 修改）+ 前置数据面 21 个源文件/测试（1 新增 / 20 修改）；完成度 ✅；遗留 1 项（SQP4 文件级端到端测试，§10 G3）。**

---

## 4. Phase 3：Transport Port

> 依据：doc11 §3、doc08 §1.4c。状态：**✅ 完成**（Raft 核心只依赖 `RaftTransport`；客户端/工具已迁 `ClientTransport`）。

| 文件 | 新增/修改 | 类别 | 用途 | 未完成 TODO / 现状 |
|---|---|---|---|---|
| `src/include/replication/raft_transport.h` | 新增 (16:07) | 源码 | `RaftTransport` Port + `NetworkFaults` | 无 TODO |
| `src/include/replication/client_transport.h` | 新增 (16:08) | 源码 | `ClientTransport` 窄接口（客户端/工具用） | 无代码 TODO；仍 include `tcp_transport.h`（B2-③，§10 G6） |
| `src/include/replication/tcp_client_transport.h` | 新增 (16:09) | 源码 | `TcpClientTransport` 适配器 | 同上 |
| `src/include/replication/rpc_metrics.h` | 新增 (16:05) | 源码 | `RpcKind`/`RpcMetricsPort`，从 `tcp_transport` 抽出 | 无 TODO |
| `src/include/replication/faulty_raft_transport.h` | 新增 (16:05) | 源码 | 故障注入 Decorator（分区/丢包） | 无代码 TODO；与 `TcpTransport` 内部 `faults_/drop` 存在双份故障注入（doc11 §3；`tcp_transport.h:85,678` 仍在，§10 G5） |
| `src/include/replication/in_memory_raft_transport.h` | 新增 (16:08) | 源码 | 单测用 InMemory `RaftTransport` | 仍 include `tcp_transport.h`（B2-③） |
| `src/include/replication/replicated_wal.h` | 修改 (16:40) | 源码 | transport 改为 `RaftTransport *`（`SetRaftTransport`）；保留 harness 用途 | 无代码 TODO；`SetTcpTransport` 兼容方法已不存在（doc11 该项已解决）；内部仍有第二套独立 Raft 状态（doc14 §4.2，harness 非本阶段范围） |
| `src/replication/replicated_wal.cpp` | 修改 (16:40) | 源码 | 同上实现 | 仍 include `tcp_transport.h`（B2-③） |
| `src/include/replication/tcp_transport.h` | 修改 (**00:47，R0 后**) | 源码 | `ReplicaServer` 主头：`TcpTransport : RaftTransport`、方法 override、`SetTransport(RaftTransport*)`、RPC 派发声明；R0 后加 `apply_mutex_` 与锁契约注释 | 无代码 TODO；**遗留**：客户端 4 个 RPC 结构体仍在 `tcp_transport.h:51-76`（B2-②）；`current_term_committed_` 未收进 `RaftState`（R-INV-04 派生态）；生命周期 setter/latch 未收口（B6）；`log_append_latch_` 跨 fsync（B5） |
| `src/replication/tcp_transport.cpp` | 修改 (**00:47，R0 后**) | 源码 | 网络/wire/`ReplicaServer` 1.7k 行实现；R0 后 4 处收口（§1.3） | 无代码 TODO；遗留见上 + R-INV-09（self match 用 `LastIndex` 而非 `persisted_index_`，`MajorityIndexLocked` 现实现）；B4（`on_higher_term` void、`adopt_leader` 失败 `reply.term=0`） |
| `tools/bustub-replica/main.cpp` | 修改 (16:06) | 源码（工具） | 用 `FaultyRaftTransport` 包 `TcpTransport`；SQL 走 service | 无 TODO |
| `tools/bustub-sql-client/main.cpp` | 修改 (16:06) | 源码（工具） | 改为依赖 `ClientTransport`（`TcpClientTransport`）；`client_id`、`--stale-read`、BEGIN txn、follower read、TXN_MISMATCH 状态查询 | 无 TODO |
| `tools/raftctl/raftctl.cpp` | 修改 (16:09) | 源码（工具） | 改为依赖 `ClientTransport` | 无 TODO |
| `test/replica/transport_port_test.cpp` | 新增 (16:06) | 测试 | 4 个用例：类型关系、Fake `RaftTransport`、InMemory、FaultyProxy 分区 | 无 TODO；已在 `ci.sh` TARGETS |

**Phase 3 小结：14 个文件（7 新增 / 7 修改）；完成度 ✅；遗留 5 项：客户端 RPC 结构体未迁 `raft_messages.h`、6 个消费方反向 include、`replication-demo`/`replicationd` 仍直连 `TcpTransport`（`tools/replication-demo/replication-demo.cpp:220,309`、`tools/replicationd/replicationd.cpp:323`）、双份故障注入、`ClientTransport` 偏宽（含 `QueryStats`）。**

---

## 5. Phase 4：StateMachineHost / SnapshotService / RaftNode

> 依据：doc11 §4、doc14（审核）、doc15（锁契约）、doc12（S1–S6 拆分方案）。**状态：08:22 快照为部分完成；最终已完成**——StateMachineHost ✅、SnapshotService ✅、RaftNode ✅（S4/S5/S6 于 2026-11-27 16:21–18:32 完成，见 §0.0）。

### 5.1 模块与构建文件

| 文件 | 新增/修改 | 类别 | 用途 | 未完成 TODO / 现状 |
|---|---|---|---|---|
| `src/include/replication/state_machine_host.h` | 新增 (16:18) | 源码 | Phase 4.1：`StateMachineHost` 统一 Apply/Query/Serialize/Restore 的状态机锁 | 无代码 TODO；doc12 R6 约束（禁止把 Apply 改成回调）仍须在 S4 保持 |
| `src/replication/state_machine_host.cpp` | 新增 (16:18) | 源码 | host 的互斥与委托实现 | 无 TODO |
| `src/include/replication/snapshot_service.h` | 新增 (17:09)，R0 后 00:47 仅加注释 | 源码 | Phase 4.2：`SnapshotService` + `SnapshotContext`（13 个回调）+ `SnapshotMetrics`；take/send/load/**install-chunk** | 无代码 TODO。**注释未同步**：文件头仍写“install 仍暂时留在 ReplicaServer（下一步迁入）”，但 `InstallChunk` 已在本类内（§10 B10） |
| `src/replication/snapshot_service.cpp` | 新增 (17:20)，R0 后 00:48 仅加注释 | 源码 | take/send/load/install 实现；stage 文件、chunk budget、每 peer 发送进度 | 无代码 TODO；遗留 R-SNAP-04（先 publish 再 restore）、R-SNAP-07（回调持 service 锁重入 `latch_`）等 doc14 B7 未清项 |
| `src/include/replication/raft_state.h` | 修改 (22:28) | 源码 | S1：Raft 状态（role/term/vote/leader）单一真相，无锁无 IO | 无代码 TODO；`current_term_committed_` 仍是 `ReplicaServer` 字段（`tcp_transport.h:531`），R-INV-04 未完全收口 |
| `src/include/replication/raft_messages.h` | **新增 (22:10)** | 源码 | S2 前置：Raft RPC 8 个结构体迁出 `tcp_transport.h`（AppendEntries/RequestVote/Snapshot/SnapshotChunk 的 Req/Reply） | 无代码 TODO；**客户端 4 个 RPC 结构体（Propose/Query/Sql 等）尚未迁入**（B2-②，§10 G6）；**不在 R0 备份内**（§9） |
| `src/include/replication/raft_node.h` | 新增 (22:39) | 源码 | S2：`RaftNode` 骨架 + 3 个纯函数（`MajorityIndex`/`AdvanceCommitIndex`/`ResetElectionDeadline`）+ 最小装配/观测接口 | 无代码 TODO；**S4/S5 未开始**：字段/唯一 Raft 锁/算法方法仍全在 `ReplicaServer`。B10-①：`MajorityIndex` 注释“有 n−n/2 个节点 ≥ 它”对偶数 n 错误（n=4 实际 3 个） |
| `src/replication/raft_node.cpp` | 新增 (22:39) | 源码 | 纯函数实现 + 构造/装配 | 同上；S2 版 `RaftDeps` 只有 3 个依赖，S4 需扩到 6 个（doc12 §1.4） |
| `src/replication/CMakeLists.txt` | 修改 (22:39) | 构建 | 加入 `raft_node.cpp`（`state_machine_host.cpp`/`snapshot_service.cpp` 已在此前加入） | 无 TODO；R0 覆盖且未变 |

### 5.2 Phase 4 测试（2 个新增 + 1 个修改）

| 文件 | 新增/修改 | 类别 | 用途 | 未完成 TODO / 现状 |
|---|---|---|---|---|
| `test/replica/raft_node_test.cpp` | 新增 (22:41) | 测试 | S2 纯函数单测：8 `MajorityIndex` + 8 `AdvanceCommitIndex` + 4 `ResetElectionDeadline` + 3 骨架装配 = **23 例** | 无 TODO；已在 `ci.sh` TARGETS；**不在 R0 备份内** |
| `test/replica/raft_state_test.cpp` | 修改 (20:54) | 测试 | S1 状态语义：`StepDown` / 快照 / 默认值 = **9 例**（doc12 §1.5 引用时记 8 例，以当前文件为准） | 无 TODO；已在 `ci.sh` TARGETS；**不在 R0 备份内** |
| `test/replica/raft_p0_regression_test.cpp` | 新增 (23:40) | 测试 | P0 回归：higher-term 降级 / 清 `current_term_committed_` / 同 term AE 让位 / 快照 adopt 同 term 清 leader 契约 = **6 例**（doc14 审核时只有 2 例） | 无 TODO；已在 `ci.sh` TARGETS；**P0-2（append+WAL 顺序）仍无回归测试**（B3，§10 G7）；**不在 R0 备份内** |

### 5.3 Phase 4 子模块判定（对照 doc12 的 S1–S6）

| 子步 | 内容 | 现状 | 证据 |
|---|---|---|---|
| S1 | `RaftState` 单一真相化（删 4 个影子字段） | ✅ 完成 | 当前 `tcp_transport.{h,cpp}` 已无 `role_/current_term_/voted_for_/leader_id_`；读写走 `raft_state_`。残留 `current_term_committed_`（R-INV-04） |
| S2 | `raft_messages.h` + `RaftNode` 骨架 + 3 纯函数 | ✅ 完成（结构） | `raft_node.h/.cpp` 存在；`raft_node_test` 23 例；`src/replication/CMakeLists.txt` 已加 |
| S3 | 清现状债：13 死字段、恒 0 ratio 指标、`SetMetrics` ABBA、锁序写进头文件 | 🟨 大部分完成 | 死字段在 R0 快照已无；`raft_snapshot_send_ratio` 已不再注册（被删除，未补 `SendProgress(peer)`）；`SetMetrics` ABBA 于 **R0 后**修复；锁序注释在 `tcp_transport.h` 已有 |
| S3-B2 | 纯函数接线（3 个） | ✅ 完成 | `tcp_transport.cpp:1831-1849` 已调用 `RaftNode::ResetElectionDeadline/MajorityIndex/AdvanceCommitIndex`（R0 前完成） |
| S4a/S4b | `RaftCore` 字段 + 唯一 Raft 锁搬入 `RaftNode` | ✅ 完成（最终） | S4a 聚合 + S4b 所有权迁移 16:21；gdb 证明同一状态 / 同一锁（`artifacts/ci/t08_s4b`） |
| S5a–S5d | Raft 算法方法迁移 + 客户端消息迁移 | ✅ 完成（最终） | S5a 16:45 / S5b 17:06 / S5c 17:20 / S5d 17:44；客户端消息在 `client_messages.h`（T06） |
| S6 | 收口验证（CI/TSan/文档） | ✅ 完成（最终） | R6_after 18:32；`verify_s6.py` 27/27；全量 CI 14/14 PASS（19:51） |

> **判定（最终）：Phase 4 已完成。** `StateMachineHost` ✅、`SnapshotService` ✅、`RaftNode` ✅（S4/S5/S6）。上表 08:22 的 ❌ 状态已由 §0.0 的最终状态取代。

---

## 6. 测试清单汇总

### 6.1 `test/replica/`（7 个文件，全部与 Phase 1–4 直接相关；均在 `ci.sh` TARGETS 内）

| 文件 | 用例数 | 归属 | 用途 | 状态 |
|---|---|---|---|---|
| `test/replica/sql_replica_service_test.cpp` | 2 | Phase 1 | SQL service 正常路径 / not leader | ✅ |
| `test/replica/sql_command_test.cpp` | 5 | Phase 2 前置 | SQL 命令 v2/v3 编解码 | ✅ |
| `test/replica/sql_state_machine_test.cpp` | 17 | Phase 2 | 事务/fence/物理快照/流式/去重/legacy SQP3 | ✅（缺 SQP4 e2e） |
| `test/replica/transport_port_test.cpp` | 4 | Phase 3 | Port 类型关系 / Fake / InMemory / FaultyProxy | ✅ |
| `test/replica/raft_state_test.cpp` | 9 | Phase 4 S1 | `RaftState` 语义 | ✅ |
| `test/replica/raft_node_test.cpp` | 23 | Phase 4 S2 | 纯函数 + 骨架装配 | ✅ |
| `test/replica/raft_p0_regression_test.cpp` | 6 | Phase 4 P0 | higher-term 降级 / term-commit 清理回归 | ✅（缺 P0-2） |

**合计 66 个用例。**

### 6.2 `test/recovery/`（34 个文件 = 32 个 `.cpp` + 1 个 `dst_sim.h` + 1 个 `.disabled`）

- **与 Phase 1–4 直接相关且被同批修改（16:40）的 6 个**（归属仅由 mtime 判定，无基线可 diff）：

| 文件 | 用例数 | 用途 | 状态 |
|---|---|---|---|
| `test/recovery/log_replication_test.cpp` | 9 | Step 1 commit 无 quorum 语义 | ✅ |
| `test/recovery/election_test.cpp` | 4 | 选举回归 | ✅ |
| `test/recovery/snapshot_test.cpp` | 1 | 最小快照安装 | ✅ |
| `test/recovery/partition_test.cpp` | 3 | 分区/隔离 | ✅ |
| `test/recovery/compaction_test.cpp` | 4 | WAL/日志 compaction | ✅ |
| `test/recovery/replication_concurrency_test.cpp` | 1 | 并发复制 | ✅ |

- **其余 28 个**：均为 Phase 1–4 **之前**的复制层回归基线（mtime ≤ 2026-11-24，如 `tcp_robustness`/`durability`/`wal_log`/`multi_node`/`prevote` 等），未在 Phase 1–4 中修改；其中 `log_recovery_test.cpp` 未进 `ci.sh` TARGETS、`recovery_test.cpp.disabled` 不参与编译。
- `chunked_snapshot_test.cpp`（6 例）是 **Windows 已知红测**（`SnapshotStore::SaveFromFile` 只读句柄 `_commit` 失败，根因见 §10 B9），并非 Phase 1–4 引入。

### 6.3 CI 覆盖

`scripts/linux/ci.sh:30` 的 `TARGETS` 共 **38 个**，已包含 `raft_state_test`、`raft_node_test`、`raft_p0_regression_test`、`transport_port_test`、`sql_replica_service_test`。doc12 §0.1 的“4 个新测试不在 CI”中：`raft_state_test`、`transport_port_test`、`sql_replica_service_test` 已纳入，**`log_recovery_test` 仍不在**（`log_recovery_test.cpp` 存在但未进 TARGETS；另有 `recovery_test.cpp.disabled` 不参与编译）；doc12 之后新增的 `raft_node_test`、`raft_p0_regression_test` 也已纳入。
缺口：`scripts/linux/run_tests.sh`（2026-11-24）仍未同步这 5 个新 target（§10 G8）。

---

## 7. 脚本清单（`scripts/linux`，33 个文件中的 Phase 1–4 相关项）

| 文件 | 修改时间 | 是否 R0 覆盖 | 用途 | 未完成 TODO |
|---|---|---|---|---|
| `scripts/linux/ci.sh` | 2026-11-26 23:56 | **是**（11 文件之一，R0 后未变） | 14 阶段 CI：Linux 构建 + 38 个测试 target + TSan/格式/分层/备份等 | 无代码 TODO；B3 的“Linux ctest/TSan 证据”属于环境侧，未由本次核对验证 |
| `scripts/linux/check_layers.sh` | 2026-11-23 22:27 | 否 | 分层检查：核心头不得 include `replicated_wal.h` harness | doc12 §5.1 计划把 `raft_node.h`/`raft_messages.h` 加入核心头清单，**尚未做**（§10 G8） |
| `scripts/linux/run_tests.sh` | 2026-11-24 21:24 | 否 | 复制层测试批量构建 + ctest + demo | **未同步 5 个 Phase 新 target**（`raft_state/raft_node/raft_p0_regression/transport_port/sql_replica_service`），§10 G8 |
| `scripts/linux/rebuild_sql_replica.sh` | 2026-11-25 09:07 | 否 | 重建被 fence 的 SQL 副本（停→移数据→空节点启动→等 InstallSnapshot→/readyz） | 无 TODO |
| `scripts/linux/watch_fenced_sql_replica.sh` | 2026-11-25 09:04 | 否 | 监控并自动重建 fenced SQL 副本 | 无 TODO |
| `scripts/linux/backup_sql_snapshot.sh` | 2026-11-26 09:06 | 否 | Step 3：本地快照归档 + retain | 无 TODO |
| `scripts/linux/pitr_restore.sh` | 2026-11-26 10:51 | 否 | Step 3：选快照 + 调 WAL 截断 + 生成 CURRENT | 无 TODO；对象存储仍外部 CLI（Phase 6） |
| `scripts/linux/pitr_truncate_wal.py` | 2026-11-26 10:51 | 否 | Step 3：按 target index 截断 WAL | 无 TODO |
| `scripts/linux/sync_archive_object_store.sh` | 2026-11-26 10:03 | 否 | Step 3：rclone/aws/本地镜像同步（Phase 6 对象存储的外部过渡） | 无 TODO |
| `scripts/linux/backup_snapshot.sh` / `restore_snapshot.sh` / `verify_backup.sh` | 2026-11-23 22:27 | 否 | 更早的备份/恢复/校验脚本，非 Phase 1–4 本体 | 无 TODO |

> 说明：`scripts/linux` 其余 21 个文件（build/provision/labs/Dockerfile/format_check/showcase 等）不属于 Phase 1–4 变更范围。

---

## 8. 文档清单（`docs/整合` 中 Phase 1–4 相关 9 篇）

| 文档 | 修改时间 | 类别/角色 | 与 Phase 1–4 的关系 | 已知不同步（TODO） |
|---|---|---|---|---|
| `07_Step1-4具体实施方案.md` | 11-26 16:46 | 方案（**Step 轴**） | Step 1–4 文件/API/测试/排期（与 Phase 不是同一编号轴） | 无 |
| `08_项目修改清单_Step1-3.md` | 11-26 17:29 | 清单（Step 轴） | §1.4b/1.4c/1.4d/1.5 分别登记 Phase 2/3/4/1 的文件级改动——**最接近本文的既有文档** | 未包含 R0 前后收口（R-SNAP-01/R-INV-08/LK15-01）；Phase 4 只写到 StateMachineHost 第一刀 |
| `09_系统总体框架与设计模式改造分析.md` | 11-26 16:46 | 总方案 | Ports & Adapters 分层/God Object/Phase 0–6 动机 | 无 |
| `10_PortsAdapters具体改造方案.md` | 11-26 17:21 | 具体方案 | Phase 0–6 的文件级落地步骤、测试矩阵、风险 | 无 |
| `11_Phase1-6检查与剩余问题.md` | 11-26 17:29 | 审计 | Phase 1–3 ✅、Phase 4 部分、Phase 5–6 未开始 | **§4.2“SnapshotService 未抽出”已过时**（doc12 §0.1 已指出；且 R0 后 install 互斥已补）；§4.3 RaftNode 未抽出仍成立（B10-②） |
| `12_RaftNode拆分方案.md` | 11-26 21:33 | 方案 | S1–S6 六步拆分、RaftCore 过渡聚合、61 公有方法兼容 Facade | S1/S2/S3 已完成、纯函数已接线、CI 已纳入新测试，但**文档状态标记未更新**（B10-③） |
| `13_RaftNode风险审查.md` | 11-26 21:30 | 风险审查 | 锁/生命周期/回调/快照风险清单（R-* 编号） | 部分风险已在 R0 前后修复（如 `StepDownLocked`+assert、`BecomeFollowerLocked`），文档未回填 |
| `14_Phase4已完模块审核.md` | 11-26 23:08 | 审核 | P0 修复 / `raft_messages.h` / RaftState S1 / RaftNode S2 的证据与 §8 B1–B10 阻塞清单 | B1/B2/B3/B4/B6/B7 已有部分修复；**文档未更新**（B10） |
| `15_Raft锁序与线程契约.md` | 11-27 00:19 | 契约 | 10 把锁、锁偏序、13 个 SnapshotContext 回调、C15-1~10 迁移契约 | R-SNAP-01/R-INV-08/LK15-01 已在 00:47 落实，文档写的是“待做”（B10-④） |

> 文档与代码不同步的根因：**没有 git 仓库、没有“每步一个 commit”**，doc12 §2.0 要求的“每步一 commit”无法执行（B8）。本文 §1 的哈希对账就是替代手段。

---

## 9. R0 备份未覆盖的文件（回滚缺口）

### 9.1 口径

- “R0 后新增文件”= **0 个**（全仓库排除 `build/`、`third_party/`，mtime 晚于 00:22:03 的只有 §1.3 的 4 个既有文件）。
- 本节列的“未覆盖新文件”= **Phase 1–4 期间新增、但 `artifacts/rollback/R0_20261127/` 内没有副本** 的文件 —— 这些文件**无法从 R0 回滚**。
- 另附“被修改但 R0 未覆盖”的文件，说明 R0 的回滚边界。

### 9.2 代码/测试新增文件（17 个，R0 未覆盖）

| # | 文件 | Phase | 新增时间 | 字节 | 回滚风险 |
|---|---|---|---|---|---|
| 1 | `src/include/bustub_replica/sql_replica_service.h` | P1 | 11-26 16:40 | 2371 | 回滚 R0 不影响（Phase 1 稳定，但无备份） |
| 2 | `src/bustub_replica/sql_replica_service.cpp` | P1 | 11-26 16:40 | 13322 | 同上 |
| 3 | `src/include/bustub_replica/sql_state_machine_port.h` | P1 | 11-26 16:40 | 1361 | 同上 |
| 4 | `test/replica/sql_replica_service_test.cpp` | P1 | 11-26 16:40 | 2799 | 同上 |
| 5 | `src/include/bustub_replica/storage_engine.h` | P2 | 11-26 15:47 | 2227 | 同上 |
| 6 | `src/include/bustub_replica/bus_tub_storage_engine.h` | P2 | 11-26 15:45 | 2197 | 同上 |
| 7 | `src/bustub_replica/bus_tub_storage_engine.cpp` | P2 | 11-26 15:46 | 13785 | 同上 |
| 8 | `src/include/replication/raft_transport.h` | P3 | 11-26 16:07 | 1959 | 同上 |
| 9 | `src/include/replication/client_transport.h` | P3 | 11-26 16:08 | 1280 | 同上 |
| 10 | `src/include/replication/tcp_client_transport.h` | P3 | 11-26 16:09 | 1671 | 同上 |
| 11 | `src/include/replication/rpc_metrics.h` | P3 | 11-26 16:05 | 1810 | 同上 |
| 12 | `src/include/replication/faulty_raft_transport.h` | P3 | 11-26 16:05 | 3576 | 同上 |
| 13 | `src/include/replication/in_memory_raft_transport.h` | P3 | 11-26 16:08 | 2946 | 同上 |
| 14 | `test/replica/transport_port_test.cpp` | P3 | 11-26 16:06 | 2660 | 同上 |
| 15 | `src/include/replication/raft_messages.h` | P4 | 11-26 22:10 | 2423 | **P4 关键新文件**；R0 创建时漏收（11 文件里没有它） |
| 16 | `test/replica/raft_node_test.cpp` | P4 | 11-26 22:41 | 13679 | R0 创建时未收（测试） |
| 17 | `test/replica/raft_p0_regression_test.cpp` | P4 | 11-26 23:40 | 18811 | R0 创建时未收（测试） |

> Phase 4 另有 6 个新增文件 **已被 R0 覆盖**：`state_machine_host.h/.cpp`、`snapshot_service.h/.cpp`、`raft_node.h/.cpp`。

### 9.3 文档新增文件（4 篇，R0 未覆盖）

`docs/整合/12_RaftNode拆分方案.md`（21:33）、`13_RaftNode风险审查.md`（21:30）、`14_Phase4已完模块审核.md`（23:08）、`15_Raft锁序与线程契约.md`（00:19）。文档不属于可回滚源码，但它们是 Phase 4 决策依据，建议与 R0 一起归档。

### 9.4 被修改但 R0 未覆盖的文件（Phase 1–4 范围，8 个）

`src/bustub_replica/CMakeLists.txt`、`tools/bustub-replica/main.cpp`、`tools/bustub-sql-client/main.cpp`、`tools/raftctl/raftctl.cpp`、`src/include/bustub_replica/sql_state_machine.h`、`src/bustub_replica/sql_state_machine.cpp`、`src/include/replication/replicated_wal.h`、`src/replication/replicated_wal.cpp`。

> **回滚能力评估**：R0 能保证的只有那 11 个文件；若 Phase 4 的 S4/S5 迁移失败，`ReplicaServer` 相关代码可回滚，但 Phase 1–3 的 Port 拆分、`raft_messages.h`、3 个新测试与 8 个被修改文件**没有 R0 副本**。建议在开始 S4 前补一个 `R1` 基线，把上述 §9.2–§9.4 全部纳入（doc14 §8 B8 的“R0”要求只完成了一部分）。

### 9.5 R0 覆盖的 11 文件当前状态（回滚可用性）

- **可直接回滚（7 个，逐字节未变）**：`raft_node.h`、`raft_state.h`、`state_machine_host.h`、`raft_node.cpp`、`state_machine_host.cpp`、`src/replication/CMakeLists.txt`、`scripts/linux/ci.sh`。
- **回滚会丢失 R0 后的 3 组收口修复（涉及 4 个文件）**：`tcp_transport.h/.cpp`、`snapshot_service.h/.cpp` —— 回滚到 R0 会重新引入 `SetMetrics` ABBA、`InstallChunk` 无 `apply_latch_`、`install_base` 回退、无 `apply_mutex_` 四个问题。**不要直接 `cp -a` 全量恢复**；如需回滚请按文件选择，并重新应用 §1.3 的补丁（或保留当前 4 个文件）。

---

## 10. 未完成 TODO / 阻塞项现状

> 代码内字面 `TODO/FIXME/XXX/HACK/TBD` 在 Phase 1–4 本体文件中为 **0**；下表是“文档规定的未完成项 + 本次只读核对到的当前状态”。
> 状态：✅ 已修 / 🟨 部分 / ❌ 未做。

### 10.1 doc14 §8 阻塞项（B1–B10）现状（08:22 快照；最终状态见 §0.0 的 B1–B10 表）

| ID | 内容（摘要） | 当前状态 | 证据 / 说明 |
|---|---|---|---|
| **B1** | 13 个快照死字段；`raft_snapshot_send_ratio` 恒 0；`SetMetrics` ABBA | 🟨 大部分完成 | 死字段在 R0 快照已无（`tcp_transport.h` 仅剩合法的 `snapshot_bytes_sent_total_` 等指标）；ratio 指标已不再注册（删除，未补 `SendProgress(peer)`）；`SetMetrics` ABBA 于 **R0 后**修复（先复制 `cluster_ports_` 再注册） |
| **B2** | 纯函数 0 生产调用；客户端 4 结构体仍在 `tcp_transport.h`；消费方 include 未迁 | 🟨 部分 | 纯函数**已接线**（R0 前，`tcp_transport.cpp:1831-1849`）；客户端 4 结构体仍在 `tcp_transport.h:51-76`；6 个消费方仍 include `tcp_transport.h`（`client_transport.h:7`、`tcp_client_transport.h:8`、`in_memory_raft_transport.h:11`、`sql_replica_service.h:13`、`replicated_wal.cpp:20`、`snapshot_service.cpp:14`） |
| **B3** | 新测试不在 CI；P0-1 只覆盖 Vote 一条；P0-2 无回归；Windows POSIX-only 测试 | 🟨 部分 | `ci.sh` 已含 5 个新 target（R0 前，共 38）；`raft_p0_regression_test` 已从 2 例扩到 **6 例**（23:40，覆盖 Vote/CheckQuorum/AE/snapshot adopt）；**P0-2 仍无回归测试**；Linux ctest/TSan 证据本次未验证 |
| **B4** | `on_higher_term` 吞掉落盘失败；`adopt_leader` 失败 `reply.term=0`；7 条手写降级不清 `current_term_committed_`；`StepDownLocked` 无断言 | 🟨 部分 | `StepDownLocked` 已有 `assert(term > CurrentTerm())`；`BecomeFollowerLocked` 已统一清 `current_term_committed_/lease/deadline`（R-INV-04 主体）；**`SnapshotContext::on_higher_term` 仍是 `std::function<void(int)>`**（`snapshot_service.h:32`）；`adopt_leader` 失败时 `reply.term` 仍保持默认 0（`snapshot_service.cpp:246-249`） |
| **B5** | `log_append_latch_` 跨越阻塞 `wal_writer_->Append`（Propose 串行、组提交失效） | ❌ 未决 | `tcp_transport.cpp:2200-2232`（no-op 路径 `2046` 起同样中招）仍是 `scoped_lock log_append_latch_` 包住 `log_.Append` + 阻塞 `wal_writer_->Append`；无性能对比/决策文档（B10-④） |
| **B6** | 锁序只在函数体；`StartRaft/StopRaft` 无锁；`Start()` 不可重入；`Shutdown` 无 stopping；运行期 setter UAF | 🟨 部分 | 锁序/契约注释已进 `tcp_transport.h`（R0 前后均有补充）；`lifecycle_latch_`、`stopping_`、setter 冻结/断言**仍无**（`StartRaft`/`StopRaft` 无锁；`SetSnapshotStore/SetStateMachine/SetTransport` 仍运行期可调） |
| **B7** | R-SNAP-01/R-INV-08/R-SNAP-04/R-SNAP-07/R-INV-09 等 | 🟨 部分 | **R0 后已修**：R-SNAP-01（`InstallSnapshotChunk` 持 `apply_latch_`）、R-INV-08（`apply_mutex_`）、install_base 单调 `max()`；**仍开**：R-SNAP-04（先 publish `SaveFromFile` 再 `RestoreFromFile`）、R-SNAP-07（回调持 service 锁重入 `latch_`）、R-INV-09（`MajorityIndexLocked` self 进度用 `log_.LastIndex()` 而非 `persisted_index_`） |
| **B8** | 无 git、无回滚基线 | 🟨 部分 | R0 已建立 11 文件基线（✅ 比 doc14 时好）；但**仍无 git**，R0 只覆盖 11 文件（§9，Phase 1–3 与 `raft_messages.h`/测试/文档均未覆盖） |
| **B9** | `chunked_snapshot_test` Windows 4/5 红测（`SnapshotStore::SaveFromFile` 只读句柄 `_commit` EBADF） | ❌ 未修 | `snapshot_store.cpp:330` 仍是 `fopen(state_out, "rb")` 后 `SyncFile`；`snapshot_store.cpp` mtime 11-26 10:50 未变；Linux 不受影响 |
| **B10** | 文档不同步（raft_node.h 多数派注释、doc11 §4.2、doc12 状态、B5 决策、RNG 不逐位等价） | ❌ 未做 | `raft_node.h:84-85` 仍写“有 n−n/2 个节点 ≥ 它”（偶数 n 错误）；doc11 §4.2 仍写 SnapshotService 未抽出；doc12/14/15 状态未回填；`snapshot_service.h` 头注释仍写“install 仍暂时留在 ReplicaServer” |

### 10.2 其他 Phase 级遗留（跨文档汇总）

| ID | 内容 | 来源 | 状态 |
|---|---|---|---|
| G1 | `ServerSqlConsensus` 仍在 `tools/bustub-replica/main.cpp:113`；无 `ReplicaApp`/`ReplicaBuilder`/`ReplicaConfig` | doc11 §1/§5 | ❌（Phase 5） |
| G2 | SQL RPC 无版本字段（`SqlRequest` 无 version；新旧 client/server 混跑风险） | doc11 §1/§7.1 | ❌ |
| G3 | 旧 `SQP4` 文件物理快照无文件级端到端用例（只有 `LegacySqp3SnapshotRestores`） | doc11 §2/§7.3 | ❌ |
| G4 | `replication-demo` / `replicationd` 仍直连 `TcpTransport`（未迁 Port） | doc11 §3 | ❌ |
| G5 | `TcpTransport` 内部 `faults_/drop_every_nth` 与 `FaultyRaftTransport` 双份故障注入 | doc11 §3 | ❌（`tcp_transport.h:85,678` 仍在） |
| G6 | ~~客户端 RPC 结构体未迁 `raft_messages.h` + 消费方反向 include~~ | doc12 R4 / doc14 B2 | ✅ 已关闭（T06：迁入 `client_messages.h`，消费方 include 收尾） |
| G7 | ~~RaftNode 拆分 S4/S5 未开始（Phase 4 目标未完成）~~ | doc12 §2 / doc14 §7.2 | ✅ 已关闭（S4/S5/S6 完成，见 §0.0） |
| G8 | `run_tests.sh` 未同步新 target；`check_layers.sh` 未加 `raft_node.h`/`raft_messages.h`；`replica_facade_test` 未创建 | doc12 §5.1 | ❌ |
| G9 | 无真实集群 PITR 端到端演练；无对象存储上传/下载恢复测试；大 DB/大事务压测不足 | doc11 §7.3 | ❌（Phase 6） |
| G10 | `multi_node_test.LeaderNoopCommitsBeforeRead` 偶发 no-op 超时，需查时序 | doc11 §7.3 | ❌（未复现/未定位） |

### 10.3 按“文件 × TODO”速查

- **有活跃未完成项的文件**：`src/include/replication/tcp_transport.h`（B2/B4/B5/B6/R-INV-04/R-INV-09）、`src/replication/tcp_transport.cpp`（同上）、`src/include/replication/snapshot_service.h`（B4/B10 头注释）、`src/replication/snapshot_service.cpp`（B4/B7）、`src/include/replication/raft_node.h`（B10-①注释、S4/S5 未做）、`src/replication/snapshot_store.cpp`（B9，Step 3 前置文件）、`docs/整合/11/12/14/15`（B10 文档回填）。
- **无未完成项（Phase 内已闭环）**：`state_machine_host.h/.cpp`、`raft_messages.h`（自身）、`raft_state.h`、`sql_replica_service.*`、`sql_state_machine_port.h`、`storage_engine.h`、`bus_tub_storage_engine.*`、6 个 Phase 3 Port 头、`replicated_wal.*`、3 个工具、7 个 `test/replica` 测试文件（P0-2 缺测属 tcp_transport 侧）。

---

## 11. 统计汇总与核验命令

### 11.1 数量统计

| 项 | 数值 |
|---|---|
| R0 基线文件数 | 11（+ MANIFEST） |
| R0 后修改 | 4（`tcp_transport.h/.cpp`、`snapshot_service.h/.cpp`） |
| R0 后逐字节未变 | 7 |
| R0 后新增 / 删除 | 0 / 0 |
| Phase 1 文件 | 6（4 新增 / 2 修改） |
| Phase 2 本体文件 | 6（3 新增 / 3 修改） |
| Phase 2 前置（Step 1–3 数据面） | 21（1 新增 / 20 修改） |
| Phase 3 文件 | 14（7 新增 / 7 修改） |
| Phase 4 代码/测试文件 | 12（9 新增 / 3 修改） |
| Phase 4 文档 | 4 篇（12/13/14/15，均新增） |
| Phase 1–4 相关文档合计 | 9 篇（07–15，其中 12–15 属 Phase 4） |
| Phase 1–4 相关脚本 | 12 个（§7，10 行表中最后一行含 3 个脚本） |
| `test/replica` | 7 文件 / 66 用例 |
| `test/recovery` | 34 文件（32 cpp + 1 头 + 1 disabled）；与 Phase 同批修改 6 个 |
| CI target 总数 | 38（`scripts/linux/ci.sh:30`） |
| R0 未覆盖的新增代码/测试文件 | 17 |
| R0 未覆盖的修改文件（Phase 1–4 范围） | 8 |
| 代码内 TODO/FIXME 字面标记（Phase 本体） | 0 |

### 11.2 复现命令（在仓库根目录，只读）

```bash
# 1) 11 个 R0 文件逐个对账（对照本文 §1.2：期望 4 个哈希与 MANIFEST 不同、7 个相同）
sha256sum src/include/replication/tcp_transport.h src/include/replication/raft_node.h \
          src/include/replication/raft_state.h src/include/replication/snapshot_service.h \
          src/include/replication/state_machine_host.h src/replication/tcp_transport.cpp \
          src/replication/raft_node.cpp src/replication/snapshot_service.cpp \
          src/replication/state_machine_host.cpp src/replication/CMakeLists.txt scripts/linux/ci.sh

# 2) 全仓库 R0 之后的变化（期望只有 4 个文件）
find . -type f -newer artifacts/rollback/R0_20261127/MANIFEST.md \
     -not -path './build/*' -not -path './third_party/*' | sort

# 3) 17 个 R0 未覆盖的新增文件
ls -l src/include/bustub_replica/sql_replica_service.h src/bustub_replica/sql_replica_service.cpp \
      src/include/bustub_replica/sql_state_machine_port.h src/include/bustub_replica/storage_engine.h \
      src/include/bustub_replica/bus_tub_storage_engine.h src/bustub_replica/bus_tub_storage_engine.cpp \
      src/include/replication/raft_transport.h src/include/replication/client_transport.h \
      src/include/replication/tcp_client_transport.h src/include/replication/rpc_metrics.h \
      src/include/replication/faulty_raft_transport.h src/include/replication/in_memory_raft_transport.h \
      src/include/replication/raft_messages.h \
      test/replica/sql_replica_service_test.cpp test/replica/transport_port_test.cpp \
      test/replica/raft_node_test.cpp test/replica/raft_p0_regression_test.cpp

# 4) R0 后 4 个文件的精确 diff（只读，不建 git 仓库；有差异时 git diff 退出码为 1，属正常）
git diff --no-index artifacts/rollback/R0_20261127/src/include/replication/tcp_transport.h src/include/replication/tcp_transport.h
git diff --no-index artifacts/rollback/R0_20261127/src/replication/tcp_transport.cpp src/replication/tcp_transport.cpp
git diff --no-index artifacts/rollback/R0_20261127/src/include/replication/snapshot_service.h src/include/replication/snapshot_service.h
git diff --no-index artifacts/rollback/R0_20261127/src/replication/snapshot_service.cpp src/replication/snapshot_service.cpp
```

---

## 附录 A：扫描口径与排除项

- **扫描目录（任务指定 13 个）**：`src/include/replication`（36 文件）、`src/replication`（20）、`src/bustub_replica`（5）、`src/include/bustub_replica`（6）、`src/catalog`（5）、`src/storage`（29）、`src/concurrency`（5）、`tools`（47）、`test/replica`（7）、`test/recovery`（34）、`scripts/linux`（33）、`docs/整合`（17，含本文）、`artifacts/rollback`（12）。
- **额外补充**（Phase 1–4 改动实际所在，任务目录列表未含头文件目录）：`src/include/catalog`、`src/include/storage`、`src/include/concurrency` —— 在 §3.2 登记。
- **未列入清单的文件**（已扫描确认存在，但在 Phase 1–4 期间未修改；属更早 P0–P5 基线或上游 BusTub 代码）：`src/include/replication` 另有 19 个 `.h`（`byte_order/config/crc32/fault_injection/file_util/hard_state/http_server/linearizability/log/log_store/metrics/raft_types/snapshot_file/startup/version/wal_file/wal_record/wal_storage/wal_writer`）、`src/replication` 另有 12 个 `.cpp`（`config/fault_injection/file_util/hard_state/http_server/log/metrics/snapshot_file/startup/wal_file/wal_record/wal_writer`）、`src/catalog` 3 个（`column/schema/table_generator`）、`src/storage` 26 个（如 `disk/*`、`page/*`、`index/extendible_*` 等）、`src/concurrency` 4 个（`lock_manager/transaction_manager_impl/watermark/CMakeLists`）、`tools` 44 个（`shell`、各类 bench、`replicationd`、`replication-demo` 等，后者仅作为 Phase 3 未迁移证据被引用）、`scripts/linux` 21 个（`build/provision/labs/Dockerfile/format_check/showcase` 等）、`docs/整合` 7 篇（`00`–`06`，学习卷/背景资料）。
- **排除**：`build/`、`build-linux*`、`third_party/`、`.git`（不存在）、`annotations/`、`artifacts/showcase*`、`artifacts/debug-win`（运行数据，非源码）、`docs/` 下非 `整合` 目录（历史文档，不属 Phase 1–4 变更）。
- **“新增/修改”判定**：新增 = 文件在 Phase 1–4 期间首次出现且不在 R0 备份/更早基线；修改 = 既有文件在 Phase 1–4 期间 mtime 变化或在 R0 对账中 SHA256 不同。无 git 时以 mtime + 文档登记交叉判定，标注“推定”的条目仅 §6.2 的 6 个同批文件。

## 附录 B：关键证据文件与行号

| 证据 | 位置 |
|---|---|
| R0 基线清单/SHA256/恢复方法 | `artifacts/rollback/R0_20261127/MANIFEST.md` §2/§3 |
| Phase 1–3 验收表 | `docs/整合/11_Phase1-6检查与剩余问题.md` §0–§4 |
| Phase 1–4 文件级登记（Step 轴） | `docs/整合/08_项目修改清单_Step1-3.md` §1.4b/1.4c/1.4d/1.5 |
| Phase 4 审核与 B1–B10 | `docs/整合/14_Phase4已完模块审核.md` §1.1/§7/§8 |
| 锁序与线程契约 | `docs/整合/15_Raft锁序与线程契约.md` §0/§3/§6/§7 |
| RaftNode 拆分 S1–S6 | `docs/整合/12_RaftNode拆分方案.md` §0/§2/§4/§5 |
| 纯函数接线证据 | `src/replication/tcp_transport.cpp:1831-1849` |
| `apply_mutex_` / `apply_latch_` 契约 | `src/include/replication/tcp_transport.h:385-450`（`apply_latch_` 在 395、`apply_mutex_` 在 441） |
| R-SNAP-01 install 临界区 | `src/replication/tcp_transport.cpp:1555-1566`、`src/replication/snapshot_service.cpp:236-350` |
| install_base 单调化（R0 后） | `src/replication/tcp_transport.cpp:1179-1195` |
| SetMetrics ABBA 修复（R0 后） | `src/replication/tcp_transport.cpp:1628`（函数）、`1693`（B6/LK15-01 修复注释） |
| CI target 列表 | `scripts/linux/ci.sh:30` |
| `SnapshotStore` Windows 根因 | `src/replication/snapshot_store.cpp:330-331`、`src/replication/file_util.cpp:27` |
| R0 后 4 文件完整哈希 | 本文 §1.3 |

---

*本文是只读统计报告，不是完成度声明。证据截止 2026-11-27 08:22；R0 后 4 个文件的行为改动未经过本次构建/测试验证。*
