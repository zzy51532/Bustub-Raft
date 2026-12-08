# 17 Phase 4 后续执行计划（S3 收尾 → S6 交付）

> **文档编号**：17（接续 [14_Phase4已完模块审核.md](14_Phase4已完模块审核.md)、[15_Raft锁序与线程契约.md](15_Raft锁序与线程契约.md)、
> [16_Phase1-4修改文件清单.md](16_Phase1-4修改文件清单.md)）。doc16 是并行的只读对账任务（08:33 落盘），本文引用其
> "R0 后只有 4 个文件变化 / 17 个新增文件与 8 个修改文件未被 R0 覆盖"的结论，作为 T01/T03 的输入。
>
> **编写时间**：2026-11-27 08:23–09:30（Asia/Shanghai）。**基线**：当前工作区源码，最后改动 2026-11-27 00:47–00:48。
>
> **范围**：只给"谁、在什么文件、做什么、怎么验收、怎么回滚、能不能并行"的执行规格；**不含任何代码 diff**，
> 也不要求本文件作者修改源码。上游方案见 [12_RaftNode拆分方案.md](12_RaftNode拆分方案.md)（下称 doc12）、
> 风险审查见 [13_RaftNode风险审查.md](13_RaftNode风险审查.md)（doc13）、已完模块审核见 doc14、锁序/线程契约见 doc15。
>
> **本文件是执行计划，不是完成度声明。** 计划内的每一步都必须按 §5 的检查点留下可复现证据，否则不得标 ✅。

---

## 0.0 Phase 4 最终状态回填（2026-11-27 20:40）

> 本文写于 Phase 4 执行前（2026-11-27 08:23–09:30），正文的"现状 / 未完成 / NO-GO"均为**当时快照**，不再是当前状态。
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

> **对本文的直接影响**：本文是 08:23–09:30 的执行计划，§0/§1/§2 的"未做"状态已被实际执行覆盖。
> 实际执行结果（按任务卡）：
>
> | 任务 | 计划内容 | 实际结果 |
> |---|---|---|
> | T01 R0b | 226 文件回滚基线 | ✅ 226/226 OK |
> | T02 全量 CI 基线 | Linux + Windows | ✅ Linux 14/14（4 PASS / 2 次阶段 flake 后闭环）；Windows 由 t02w_post_t06 补绿（177 pass / 4 skip / 0 fail） |
> | T03 final auditor A | Gate-A | ✅ doc18 = PASS / GO |
> | T04 R-SNAP-02/03/04 + B4 | 快照 / 回调 | ✅ PASS（带条件；C6 由 R-SNAP-07 契约文档化收口） |
> | T05 B6 生命周期 | lifecycle / C15 | ✅ 实现落地；CONDITIONAL 由 **S4-B0-1（T05T）** 补齐测试与 `shutdown_done_` 原子化后闭环 |
> | T06 B2 消息头 | 客户端结构体迁移 | ✅ PASS（偏差：新建 `client_messages.h`；wire/ABI 逐字段一致） |
> | T07 S4a | `RaftCore` 聚合 | ✅ 完成（R4a） |
> | T08 S4b | 所有权迁入 `RaftNode` | ✅ 完成（16:21，`artifacts/ci/t08_s4b`） |
> | T09 S5 前置正确性 | R-SNAP-07/10、R-INV-06/09 等 | ❌ **未作为独立任务执行**；R-SNAP-07 契约已落，R-SNAP-10 / R-INV-06 / R-INV-09 最终树仍开放 |
> | T10 S5a | 观测 / 配置 / lease | ✅ 完成（16:45） |
> | T11 S5b | 持久化 / commit / apply / GC / 恢复 | ✅ 完成（17:06） |
> | T12 S5c | follower 入站 | ✅ 完成（17:20） |
> | T13 S5d | leader 循环 / 客户端路径 | ✅ 完成（17:44） |
> | T14 R5 lease / ReadIndex | 建议纳入 | ❌ **未执行**（无证据）；lease/ReadIndex 保持原语义，R-INV-11..15 开放 |
> | T15 S5e | 解散 `RaftCore` | ✅（范围收窄为"删别名 + 19 访问器"；`RaftCore` 解散归 S6） |
> | T16 S6 | Facade 定型 + 全量验证 | ✅ 完成（R6_after 18:32；19:51 全量 CI PASS） |
> | T17 / B9 | Windows `chunked_snapshot_test` | ✅ 关闭（T17 + T17F） |
> | T18 final auditor F | 交付判定 | ✅ 由 [`20_Phase4完成报告.md`](20_Phase4完成报告.md) 承接 |
>
> **执行偏差登记**：① T15/T16 编号与内容相对本文有收窄/合并；② T06 新建 `client_messages.h`；
> ③ T05/T05T 与 T17F、t02w 触碰了计划外文件（`wal_writer.*`、`tools/bustub-replica/main.cpp`、
> `snapshot_state_test.cpp`、`snapshot_store.cpp`、`sql_state_machine.cpp`），均登记为 S4 前已接受偏差；
> ④ Windows 在 S4–S6 后未重建（`build/` 冻结，见 doc20 §6）；⑤ T09/T14 未执行（见上表）。

## 0. 结论摘要（先看这 8 条）

1. **Phase 4 的"准备期"基本完成，主体拆分（S4/S5/S6）一行未做**：S3 死字段清理、B1 `SetMetrics` 锁外注册、
   B2 纯函数接线、B4 大半（`StepDownLocked`/`BecomeFollowerLocked`/getter 角色保护）已在 2026-11-27 00:48 前的
   工作区落地；但 `tcp_transport.cpp` 仍有 **3460 行**，`RaftNode` 仍是 **165 行 S2 骨架**（未接线，`raft_core_` 全仓 0 引用）。（08:23 快照；最终 S4–S6 已全部完成，见 §0.0）
2. **最近一次源码改动（00:47–00:48）发生在 doc15（00:19）之后，从未被审计**。改动集 = R-SNAP-01（v2 install 加
   `apply_latch_`、`install_base` 改 max）、R-INV-08（新增 `apply_mutex_`）、B1（`SetMetrics` 锁外注册）、
   锁序注释。这批改动是"未审计的正确性修复"，必须由独立 final auditor 补审（T03）后才能作为 S4 的起点。
3. **R0 回滚基线已过期，不能直接用于 S4 回滚**：`artifacts/rollback/R0_20261127/` 建于 00:21，早于 00:47 改动；
   `tcp_transport.h` 26864→29339 字节、`tcp_transport.cpp` 126243→129544 字节，SHA256 已不同（§0.1 有对照）。
   进入任何源码改动前必须先建 R0b（T01）。
4. **全量 CI 自 doc14（23:08）之后没有可引用的证据**：Windows `build/` 的 ninja 日志停在 22:55（落后源码约 2 小时，
   23:40 新增的 6 个 P0 回归用例与 00:47 改动都没在 Windows 上跑过）；WSL `/home/administrator/bustub` 已同步到
   00:48 源码（抽查 4 个核心文件 SHA 与 Windows 全同）、`build-linux/.ninja_log` 更新到 00:48（含新 target），
   但 **`build-tsan` 停在 11-26 17:27，无任何 TSan 证据**；`/tmp` 下也没有 `ci_*.log` 可引用。
   → 需要一个"全量 CI 基线"（T02），否则后面每个批次的"是否回归"没有参照。
5. **剩余阻塞分四层**：P0 = 全量 CI + final auditor（不进 S4 的两个硬门禁）；P1 = R-SNAP-02/03/04 + B4 残留
   + B6 生命周期 + B2 消息头 + S4a/S4b；P2 = S5b/S5d 前置正确性 + S5a–S5e + S6；并行轨 = Windows B9。
   用户清单里的 7 项在本文落成 **T02/T03/T04/T07/T08/T10–T15/T16/T17**；另外 **T01/T05/T06** 是 doc14 §8
   与 doc15 §6.6 强制要求、清单未显式列出但缺了就 NO-GO 的三项。
6. **并行度很低**：真正可并行的只有 2 条——(a) T01（只写 `artifacts/rollback/`）∥ T02（只写构建目录/`ci.sh`）；
   (b) T17（只写 `snapshot_store.cpp`）∥ S4/S5 代码链。**S4 之后所有代码任务共用 `tcp_transport.*`/`raft_node.*`/
   `snapshot_service.*` 同一文件族，必须严格串行**（同一把锁的语义前后依赖，无法用 diff 二分）。
7. **硬约束（违反即回滚该 commit）**：不改 wire 编码、不改 WAL/SnapshotStore 磁盘格式、不改现有测试文件语义
   （只允许新增用例/新增测试文件）、不改 `CMakeLists.txt`（新测试靠 `test/CMakeLists.txt` 的 `GLOB_RECURSE` + 重新
   configure 自动纳入）、不引入 git（沿用文件快照 + patch 的回滚机制）。
8. **总估时 13–18 人日**：T02+T03 1–2 天 → T04–T06 2.5–3.5 天 → T07+T08 1.5–3 天 → T09+T14+S5 5–7 天 →
   T16 2–3 天 → T18 0.5 天；T17 0.5 天可完全并行。时间不含 Phase 5/6。

### 0.1 当前基线事实（2026-11-27 00:48，全部可复现；行数 / 状态为当时快照，最终见 §0.0）

| 对象 | 数值 / 证据 |
|---|---|
| `src/replication/tcp_transport.cpp` | **3460 行 / 129544 B**，mtime 00:47:40，SHA256 `9f664909…`（doc12 基线 3423 行；doc14 审核时 125966 B） |
| `src/include/replication/tcp_transport.h` | **687 行 / 29339 B**，mtime 00:47:49，SHA256 `3c792210…`（doc12 基线 650 行；doc14 时 26636 B） |
| `src/replication/snapshot_service.cpp` | 354 行 / 13636 B，mtime 00:48:01，SHA256 `d87b827b…` |
| `src/include/replication/snapshot_service.h` | 110 行 / 4136 B，mtime 00:47:55，SHA256 `69b7ddc0…` |
| `src/replication/raft_node.cpp` | 119 行 / 4848 B，mtime 11-26 22:39，SHA256 `7945c254…`（S2 后无改动） |
| `src/include/replication/raft_node.h` | 165 行 / 7383 B，mtime 22:39，SHA256 `fa87a9a2…`（S2 骨架，含 `RaftDeps` 3 个依赖） |
| 锁/状态代码密度 | `tcp_transport.cpp` 中 79 行出现 `latch_`、95 行出现 `std::scoped_lock`；`snapshot_service.cpp` 10 行、`state_machine_host.cpp` 8 行；87 行出现 `raft_state_`、`raft_core_` **0** 处 |
| 测试文件 | `test/recovery/*.cpp` 32 个 + `test/replica/*.cpp` 7 个 = **39 个**；CI `TARGETS` **38 个**（缺 `log_recovery_test`） |
| 新测试体量 | `raft_node_test` 23 个用例；`raft_p0_regression_test` 6 个用例（23:40 扩写，未在 Windows/CI 实际跑过）；`raft_state_test` 9 个（doc14 记录） |
| Windows 构建 | `build/.ninja_log` mtime 11-26 22:55（**落后源码**；Windows 侧 23:40 的测试与 00:47 的改动均未构建/运行） |
| WSL 源码副本 | `/home/administrator/bustub` 已与 Windows 00:48 源码同步（抽查 `tcp_transport.h`、`tcp_transport.cpp`、`snapshot_service.cpp`、`raft_messages.h` 的 SHA256 与 Windows 全同） |
| WSL 构建目录 | `build-linux/.ninja_log` mtime 00:48（已增量构建新 target：`raft_node_test` 23:49、`raft_p0_regression_test` 23:55）；`build-tsan/.ninja_log` mtime **11-26 17:27（过期）**；`build-asan`/`build-cov` 存在 |
| WSL 运行状态 | Ubuntu 发行版当前为 Stopped；执行 Linux 任务前需 `wsl -d Ubuntu` 启动 |
| 回滚基线 | `artifacts/rollback/R0_20261127/` 11 个文件（00:21 建，**不能直接作为 S4 回滚点**：00:47 后 4 个文件已变，SHA 对不上；且 doc16 §9 统计 R0 未覆盖 **17 个新增代码/测试文件 + 8 个被修改文件**）。doc16 §1.3 已逐项对账：R0 后的行为变化恰好是 4 处（`install_base` 单调化、`InstallSnapshotChunk` 加 `apply_latch_`、`ApplyCommitted` 加 `apply_mutex_`、`SetMetrics` 锁外注册），`snapshot_service.*` 仅注释。→ 仍需 R0b（T01）把工作区补成完整回滚点 |
| 版本控制 | **不是 git 仓库**（`git status` → not a git repository）；回滚只能靠文件快照 + SHA256 + patch |
| 文档索引 | `docs/整合/00_总纲.md` 只登记 01–11；12–17 未入索引；16（修改文件清单，08:33）与本文 17 已落盘；18/19（终审报告）尚不存在 |
| CI 脚本 | `scripts/linux/ci.sh` 已含 38 target（00:47 前加了 `raft_state/raft_node/raft_p0_regression/transport_port/sql_replica_service`）；`--quick` 跳过 ASan/TSan/UBSan/Valgrind/覆盖率/p4/p5 |
| 已知红 | Windows `chunked_snapshot_test` 4/5 失败（B9，根因 `SnapshotStore::SaveFromFile` 对只读句柄 `_commit` 返回 EBADF）；POSIX-only 用例在 Windows 整体 skip |

> 复现命令见 §9.2。以上事实中"23:40 的 6 个 P0 用例未跑过"与"TSan 无证据"是**当前最大的证据缺口**，
> 也是 T02/T03 存在的理由。

### 0.2 时间线与证据缺口（为什么需要 final auditor）

| 时间（11-26/27） | 事件 | 证据文档 |
|---|---|---|
| 21:30 / 21:33 | doc13 风险审查 / doc12 拆分方案完成 | 13 / 12 |
| 22:00–22:41 | P0-1、P0-2、`raft_messages.h`、S1、S2（骨架+纯函数+23 单测）落地，共 11 个文件 | doc14 §1.1、§2 |
| 22:43–23:08 | doc14 只读审核（结论：S4 条件性 GO、S5 NO-GO，列 B1–B10） | 14 |
| 23:40 | `raft_p0_regression_test.cpp` 扩到 6 个用例（B3 部分） | 文件 mtime |
| 23:56 | `ci.sh` 的 `TARGETS` 补 5 个 target（B3 部分） | `ci.sh` mtime |
| 00:19 | doc15 锁序/线程契约完成（基于当时代码） | 15 |
| 00:21 | R0 文件快照（B8 部分，11 文件） | `artifacts/rollback/R0_20261127/MANIFEST.md` |
| 00:47–00:48 | **未审计改动**：R-SNAP-01（v2 install 持 `apply_latch_`、`install_base` max）、R-INV-08（`apply_mutex_`）、
B1（`SetMetrics` 锁外注册）、锁序注释、`SnapshotService::InstallChunk` 注释 | 本文 §1.1、T03 |
| 08:22–08:33 | 并行只读任务完成 doc16（Phase 1–4 修改文件清单）：R0 后仅 4 文件变化、行为变化 4 处、R0 未覆盖 17 个新增 + 8 个修改文件 | 16 |
| 08:23–08:36 | 本文撰写（只读审查；未改任何源码/CMake/构建目录） | 本文件 |

**证据缺口**：① 00:47 改动的正确性没有独立复核（尤其 `apply_mutex_` 的锁序、`SetMetrics` 改造后 gauge 的读取路径、
`install_base` 改 `max()` 后对 `persisted_index_`/`wal_base_index_` 的可见性）；② doc14 之后新增/扩写的测试没有跑过；
③ 无 TSan 证据；④ 无 git/有效 R0，无法逐行 diff 证明"只改了计划内的行"。
→ 因此 **T03（final auditor A）是 P0 门禁，不是可选项**。

### 0.3 本计划的硬约束

1. **不改 wire 编码**：`tcp_transport.cpp` 的 `Encode*/Decode*` 只允许跟随结构体搬迁改 `#include`/类型位置，不允许改字段顺序/语义。
2. **不改磁盘格式**：WAL 记录（`wal_record.h` 的 magic/version）、`SnapshotStore` 目录与 MANIFEST 版本、SQL 命令版本不动。
3. **不改现有测试语义**：只允许在既有测试文件里**新增**用例、或新增测试文件；不允许修改/删除既有用例去迁就实现。
4. **不改 `CMakeLists.txt`**：`raft_node.cpp` 已在 `src/replication/CMakeLists.txt`；新增测试文件由 `test/CMakeLists.txt:5`
   的 `file(GLOB_RECURSE ...)` 收集，**必须重新 `cmake -S . -B <build>`** 才能生成 target。
5. **不改 `ReplicaServer` 公有 API**：61 个公有方法（doc12 §3.2）在 S6 之前只允许增加转发、不允许删除/改签名；
   21 个既有测试文件 + 2 个工具（`tools/bustub-replica/main.cpp`、`tools/replicationd/replicationd.cpp`）必须零修改编译通过。
6. **回滚机制沿用文件快照**：不 `git init`；每步前写 `artifacts/rollback/R<n>_<date>/`（MANIFEST + SHA256 + 恢复命令），
   并在 `patches/` 存 `diff -u` 补丁（细粒度回滚 + 审计用）。格式见 §9.1。
7. **平台口径**：Windows 只做"编译 + 功能 + B9 红测跟踪"；**锁/线程的最终判据只能在 WSL/Linux 的 TSan**（doc13 R11、doc15 §8.2）。
8. **不把"测试绿"当"证据充分"**：每个 gate 必须留下命令、平台、日期、执行人、日志路径（模板见 §6.6）。

---

## 1. 已完成 / 未完成矩阵

### 1.1 主干矩阵（以 2026-11-27 00:48 工作区为准）

> 下表为 00:48 快照（历史）。最终状态见 §0.0：S4a/S4b、S5a–S5e、S6、B4/B6/B7/B9、T02/T03/T04 等均已完成。

| # | 交付物 | 计划来源 | 状态 | 现状 / 证据 | 缺口 → 任务 |
|---|---|---|---|---|---|
| S0 | P0-1 higher-term 统一降级 | doc13 §3.1 修法、doc14 B4 | ✅ 代码完成，测试未跑 | `StepDownLocked`（`tcp_transport.cpp:2439`）返回 bool + `assert(term > current)`；9/9 条可观测 higher-term 路径全部收口（doc14 §3.1）；`BecomeFollowerLocked`（:2431）统一 7 条同 term 降级路径；`CurrentTermCommitted()` 加 `role==LEADER` 保护（:1537-1542） | 6 个新回归用例（23:40 扩写）未在 Windows/Linux 实际跑过 → T02；证据固化 → T03 |
| S0 | P0-2 leader 日志 append + WAL 原子化 | doc13 §3.2 方案 A、doc14 B5 | ✅ 代码完成，**无回归测试** | `log_append_latch_`（`tcp_transport.h:407`），2 个获取点（Propose、no-op）；性能取舍已由 doc15 §9.3-4 拍板"接受 A" | 缺 T-03（并发 Propose + 重启对账）→ T09；取舍需写进 `raft_node.h` 注释 → T07 |
| S1 | `RaftState` 单一真相 | doc12 步骤 1 | ✅ | 4 个旧字段 0 残留（doc14 §4.1）；`raft_state_` 读写全部在 `latch_` 内；`SnapshotHardState()` 只用于 `PersistHardStateLocked` | 派生状态 `current_term_committed_` 已收口（B4），但 S4a 仍要把它搬进 `RaftCore` → T07 |
| S2a | `raft_messages.h`（Raft RPC 8 个结构体） | doc12 步骤 2 | ✅ | `raft_messages.h` 2423 B，`tcp_transport.h` 已 include 它；`in_memory/faulty/snapshot_service` 消费方尚未全部改 include | 客户端 4 结构体 + 消费方 include → T06 |
| S2b | `RaftNode` 骨架 + 3 纯函数 + 23 单测 | doc12 步骤 2 | ✅ | `raft_node.h` 165 行、`raft_node.cpp` 119 行；`raft_node_test` 23 用例；`src/replication/CMakeLists.txt` 已加入 `raft_node.cpp` | 仍是无锁/无线程骨架，S4b 要扩接口（`RaftConfig`/6 个 `RaftDeps`/自有 `LogStore`）→ T08 |
| S2c | 纯函数生产接线（B2-①/④） | doc14 B2 | ✅ | `MajorityIndexLocked` 转发 `RaftNode::MajorityIndex`（:1834-1839）；`AdvanceCommitLocked` 转发 `RaftNode::AdvanceCommitIndex`（:1841-1851），**clamp 行为变化已随接线生效**并在注释中说明 | clamp 的行为变化尚未回填 doc12/13（B10-④）→ T16 文档同步；S4 迁移时阈值/契约要再确认 → T07 |
| S2d | 客户端消息迁入 + 消费方 include 收尾（B2-②③） | doc14 B2 | ❌ | `ProposeRequest/Reply`、`QueryRequest/Reply` 仍在 `tcp_transport.h:51-107`；`in_memory_raft_transport.h`、`snapshot_service.cpp` 仍 include `tcp_transport.h` | T06 |
| S3a | 13 个快照死字段清理 | doc12 步骤 3 | ✅ | `tcp_transport.h` 已无 `snapshot_index_/snapshot_bytes_/snapshot_offset_/…` 符号（grep 0 命中）；对应锁/进度向量只剩 `SnapshotService` 一份 | 无 |
| S3b | `raft_snapshot_send_ratio` 恒 0 | doc12 步骤 3 | ✅（偏离 doc12 建议） | 指标与死向量**被整体删除**（全仓 0 引用 `SendProgress`/`snapshot_send_ratio`）。doc12 §6-5 原建议是"修而不删"；doc15 §9.1 已改口"不再需要" | 作为**已接受的偏差**回填 doc12/13 状态标记 → T16 |
| S3c | 锁层级文档化（R-LK-01） | doc14 B1/B6、doc15 C15 | 🟡 部分 | `tcp_transport.h` 已有 `apply_latch_/apply_mutex_/log_append_latch_` 的嵌套说明（h:387-441），B1 也已修；但 **doc15 的 10 条 C15 契约没有以文件头段落形式落地**，`raft_node.h` 也没有 | T05（tcp_transport.h 段）+ T07（raft_node.h 段） |
| B1 | `SetMetrics` 锁外注册（LK15-01 ABBA） | doc14 B1、doc15 §6.3 | ✅ 代码完成，无定向测试 | `SetMetrics`（:1628 起）现在先在锁内复制 `cluster_ports`、释放后再 `Register*`（:1693 注释）；但 `metrics_test` 用的是"先 SetMetrics 再 Start"的安全顺序，覆盖不到 ABBA 窗口 | T-LK-01 定向测试 → T05 |
| B3 | 测试进入 CI + P0 覆盖 | doc14 B3 | 🟡 部分 | `ci.sh` TARGETS 38（补了 `raft_state/raft_node/raft_p0_regression/transport_port/sql_replica_service`）；P0-1 回归从 2 用例扩到 6 用例；**缺** `log_recovery_test`（39 个测试文件里唯一不在 CI 的）、T-03、T-LK-01..06 | T02（全量 CI + 补 target）；T05/T09（补测试） |
| B4 | higher-term 回调契约 | doc14 B4、doc15 C15-7 | 🟡 部分 | ✅ `StepDownLocked` 返回 bool + assert；✅ 7 条同 term 降级统一到 `BecomeFollowerLocked`；✅ getter 角色保护（R-INV-04 实现闭环）。❌ `on_higher_term` 仍是 `std::function<void(int)>` 并 `(void)` 吞掉落盘失败（`tcp_transport.cpp:1145-1151`）；❌ `adopt_leader` 失败时 `InstallChunk` 在赋值 `reply.term` 前 return（`snapshot_service.cpp:246-249`，R-SNAP-02） | T04（C4/C5） |
| B5 | P0-2 性能取舍拍板 | doc14 B5 | ✅ 决策 A（接受串行化） | doc15 §9.3-4 明确"A 是有意取舍，S4/S5 不得为吞吐撤锁；要修走方案 B（独立任务 + 磁盘格式版本号）" | 需要把该警告写进 `raft_node.h` 文件头 → T07 |
| B6 | 生命周期/线程契约（R-TH-01/02/03、R-LK-05、配置冻结） | doc14 B6、doc15 C15-6/C15-8 | 🟡 部分 | `StartRaft/StopRaft` 仍无锁（:1795/:1803）；`Start()` 不可重入（:1215）；`Shutdown` 无 `stopping_`（:1810）；运行期 setter 仍可替换裸指针；B6 要求的 `lifecycle_latch_`/状态枚举/幂等未落地 | T05 |
| B7 | 快照/Apply 正确性（R-SNAP-01/03/04/07/10、R-INV-08/09） | doc14 B7、doc15 C15-5 | 🟡 部分 | ✅ R-SNAP-01：`InstallSnapshotChunk`（:1555）在调用 `SnapshotService::InstallChunk` 前取 `apply_latch_`；`install_base` 的 `commit/persisted/last_applied/wal_base` 改成 `max()`（:1179-1195）。✅ R-INV-08：`apply_mutex_`（h:441）串行化 `ApplyCommitted`（:1455 起）。❌ R-SNAP-02/03/04、R-SNAP-07（契约文档）、R-SNAP-10（`TakeSnapshot` 不在 apply 串行区内）、R-INV-09（self match 用 `LastIndex` 而非 `persisted_index_`）；这些修复**没有任何新测试** | T04（02/03/04）、T09（07/10/INV-09 + 测试） |
| B8 | 回滚基线 | doc14 B8、doc13 §5.4 | 🟡 部分 | R0 已建（11 文件，00:21），但**早于 00:47 改动**，SHA 已对不上；无 R0b/R1；无 git | T01（R0b）；后续每任务一个基线 → §9.1 |
| B9 | Windows `chunked_snapshot_test` 红测 | doc14 B9 | ❌ | 根因已定位：`snapshot_store.cpp` 的 `SaveFromFile` 用 `fopen(...,"rb")` 打开 `state.bin` 后 `file::SyncFile`，Windows `_commit` 对只读句柄返回 `EBADF`；Linux 不受影响。本审核基线仍在 | T17 |
| B10 | 文档同步 | doc14 B10 | ❌ | `00_总纲` 只到 11；`11` 的 §4.2/§4.3 仍写"SnapshotService/RaftNode 未抽出"；doc12/13/14 的 P1 状态标记过期；`raft_node.h:84-86` 的多数派公式注释错误 | T16（文档收口）+ T18（终审复验） |
| S4a | `RaftCore` 聚合打包 | doc12 步骤 4a | ❌ | `raft_core_` 全仓 0 引用；Raft 字段仍散落在 `ReplicaServer`（h:379-564） | T07 |
| S4b | 所有权转给 `RaftNode` | doc12 步骤 4b | ❌ | `ReplicaServer` 仍是状态宿主；`RaftNode` 仍绑定外部 `LogStore&`、`RaftDeps` 只有 3 个依赖 | T08 |
| S5a | 观测/配置/租约迁移（约 140 行） | doc12 步骤 5a | ❌ | — | T10（前置 T14） |
| S5b | 持久化/commit/apply/日志 GC/v1 install/恢复（约 220 行） | doc12 步骤 5b | ❌ | — | T11（前置 T09） |
| S5c | follower 入站（约 170 行） | doc12 步骤 5c | ❌ | — | T12 |
| S5d | leader 循环与客户端路径（约 500 行） | doc12 步骤 5d | ❌ | — | T13（前置 T14 的 R5） |
| S5e | 解散 `RaftCore` | doc12 步骤 5e | ❌ | — | T15 |
| S6 | Facade 定型 + 单测 + 全量等价验证/收口 | doc12 步骤 6 | ❌ | — | T16 |
| — | 全量 CI 基线 | doc14 §8-B3、doc15 §8 | ❌ | Windows/Tsan 均无最近证据（§0.1） | T02 |
| — | final auditor | 用户清单、doc14 审核模式的延续 | ❌ | 00:47 改动未审计；`docs/整合/18_Phase4终审.md` 不存在（编号 18/19 为本文建议；如被并行任务占用则顺延） | T03（Gate-A）、T18（Gate-F） |
| — | Phase 1–4 修改文件清单（R0 对账） | 并行只读任务 | ✅ | doc16（08:33）：R0 后仅 4 文件变化（doc16 §1.3）；R0 未覆盖 17 个新增代码/测试 + 8 个修改文件 + 4 篇文档（doc16 §9） | 作为 T01/T03 的输入；R0b 需补足回滚缺口 |
| — | 本计划 | 用户要求 | ✅ | 本文件 | 随执行回填实际数字（T16/T18） |

### 1.2 doc13 风险清单逐条状态（相对当前 00:48 代码）

> 用法：S4/S5 每个 commit 的 review 都要对照本表更新一次；状态符号：✅ 已修且有证据 / 🟡 部分 / ❌ 仍开放（有任务）/ 🧊 明确豁免或延后。

| 风险 ID | doc13 级别 | 当前状态 | 当前证据 / 说明 | 覆盖任务 |
|---|---|---|---|---|
| R-INV-01（抬 term 不降级） | P0 | ✅ | `StepDownLocked` 统一收口，9/9 路径（doc14 §3.1） | 证据补齐 T02/T03 |
| R-INV-02（Apply 抬 term 不清票） | P1 | ✅ | `Apply()` 更高 term 走 `StepDownLocked`（`raft_state_.StepDown` 清票） | T02/T03 |
| R-INV-03（`RaftState` 双写不全） | P1 | ✅ | S1 完成，旧字段 0 残留（doc14 §4.1） | T03 |
| R-INV-04（派生状态残留 / getter 无角色保护） | P2 | ✅ 实现闭环 | `BecomeFollowerLocked` 清 `current_term_committed_`/lease；getter 加 `role==LEADER`（:1537-1542）；6 个新用例覆盖 4 条路径 | T02（跑通）、T03（复核） |
| R-INV-05（并发 Propose 日志顺序） | P0 | ✅ | `log_append_latch_` 覆盖两处 append+WAL | T09（T-03 回归） |
| R-INV-06（no-op WAL 失败不回滚内存日志） | P2 | ❌ | 失败分支仍只降级、不 `TruncateFrom` | T09（与 R-INV-09 同 commit） |
| R-INV-07（`AdvanceCommitLocked` 缺 clamp） | P2 | 🟡 | 纯函数已 clamp（`std::min(candidate, LastIndex)`）并接线；`progress.commit_index` 未防御、follower 的 `match_index` 语义仍非标准（回包用自己 `LastIndex`） | T03 记录；follower 回包语义留 Phase 5（豁免见 §6.7） |
| R-INV-08（重复 apply） | P1 | ✅ 代码，❌ 测试 | `apply_mutex_` 串行化 `ApplyCommitted`（:1455 起）；无 T-04/T-05 级非幂等状态机测试 | T09（T-04/T-05） |
| R-INV-09（self match 用内存 LastIndex） | P1 | ❌ | `MajorityIndexLocked` 的 self 值仍是 `log_.LastIndex()`（:1834-1839）；`persisted_index_` 无读取点参与 commit | T09 |
| R-INV-10（commit 推进靠轮询） | P2 | ❌ | 未改（行为/时序变化，不得混入纯移动） | 🧊 延后 Phase 5（§6.7） |
| R-INV-11（ReadIndex ack 只看 term） | P2 | ❌ | `Query()` ack 判定未改 | T14 |
| R-INV-12（ReadIndex 心跳语义注释） | P3 | ❌ | 仍无注释说明 | T14（顺带） |
| R-INV-13（`peers[peer] <= 0` 过滤） | P3 | ❌ | 仍用端口号 sentinel | T14（顺带） |
| R-INV-14（lease 参数未校验、`max_clock_drift_ms_` 死配置） | P1 | ❌ | setter 只赋值，无读取 | T14 |
| R-INV-15（三套多数派确认语义不一） | P2 | ❌ | 三处各自实现 | T14（抽 predicate） |
| R-INV-16（lease 失效点漏 Vote） | P2 | ✅ | R-INV-01 修复后 `StepDownLocked` 走 `InvalidateLeaseLocked` | T03 |
| R-INV-17（election 细节） | P3 | 🧊 | 记录即可 | — |
| R-LK-01（锁层级未文档化） | P1 | 🟡 | `tcp_transport.h` 有局部注释；C15 十条未落地 | T05/T07 |
| R-LK-02（13 死字段 + 恒 0 指标） | P1 | ✅ | S3 清理（指标删除，偏差见 §1.1-S3b） | T16 回填 |
| R-LK-03（`SetMetrics` ABBA） | P1 | ✅ 代码 | 锁外注册（:1693 起）；缺 T-LK-01 | T05 |
| R-LK-04（`latch_` 内 fsync） | P2 | 🧊 接受 | doc15 §9.3-4 明确保留为"唯一历史例外"，S6 前不改 | T07（写入注释）、T16（记录） |
| R-LK-05（运行期 setter UAF） | P1 | ❌ | setter 仍可在 `Start/StartRaft` 后替换裸指针；`chunked_snapshot_test.cpp:405` 有 Start 后 `SetTransport` 的既有用法 | T05（策略）+ T08（构造注入） |
| R-LK-06（`apply_latch_` 只覆盖 follower） | P1 | 🟡 | leader 侧由 `log_append_latch_` 覆盖（设计如此）；跨域理论窗口（doc14 N7）保留 | T03 复核 |
| R-LK-07（apply/快照互斥） | P1 | 🟡 | `ApplyCommitted` 已串行（R-INV-08）；`TakeSnapshot` 未进同一串行区 | T09（R-SNAP-10） |
| R-SNAP-01（v2 install 不与 AE 串行） | P1 | ✅ 代码，❌ 测试 | `InstallSnapshotChunk` 取 `apply_latch_`（:1555-1569）；`install_base` max；无并发安装/AE 测试 | T04/T09（T-LK-04） |
| R-SNAP-02（每块 adopt 落盘 + 失败回包无 term） | P2 | ❌ | `InstallChunk` 每块先 `adopt_leader`（`snapshot_service.cpp:246`）；失败 return 时 `reply.term` 尚未赋值 | T04 |
| R-SNAP-03（install_base 忽略 WAL reset 失败） | P1 | ❌ | `wal_writer_->ResetAtBase(...)` 返回值仍被忽略（`tcp_transport.cpp:1192-1194`），`persist_errors_` 不计数 | T04 |
| R-SNAP-04（先 publish 后 restore，失败留半安装） | P1 | ❌ | `SaveFromFile`（`snapshot_service.cpp:310`）先于 `RestoreFromFile`（:315）与 `install_base`（:333） | T04 |
| R-SNAP-05（staging 只按 last_index 做键） | P2 | ❌ | `snapshot_stage_index_ != request.last_index` 即重建（:263） | 🧊 豁免/可选（§6.7） |
| R-SNAP-06（早退 installed=true 语义） | P3 | ❌ 无注释 | :250-255 | T04（注释） |
| R-SNAP-07（回调锁内重入契约缺失） | P1 | 🟡 | `snapshot_service.h` 只对 `InstallChunk` 写了 apply_latch_ 契约；13 回调表未写 | T04（C6）+ T09 |
| R-SNAP-08（install 失败不计数） | P2 | ❌ | 随 R-SNAP-03 一起修（`persist_errors`） | T04 |
| R-SNAP-09（快照 term 分两次取可能为 0） | P2 | ❌ | `TakeSnapshot` 先取 `last_applied`（:29）后取 term（:36） | 🧊 与 R-SNAP-10 一起评估（T09 可选并入） |
| R-SNAP-10（快照标号落后于内容） | P1 | ❌ | `TakeSnapshot` 不在 `apply_mutex_` 串行区内 | T09 |
| R-TH-01/02（Start/StartRaft 无锁、不可重入） | P1 | ❌ | `StartRaft/StopRaft`（:1795/:1803）无锁；`Start` 只可一次 | T05 |
| R-TH-03（Shutdown 期间仍可写） | P1 | ❌ | `Shutdown`（:1810）无 `stopping_` | T05 |
| R-TH-04（`WalWriter::Submit` 与 Stop 竞态） | P1 | 🧊 | 不在本次范围（不在用户清单；需改 `wal_writer.cpp`，与本计划文件族独立） | 建议 Phase 5 单独任务（§6.7） |
| R-TH-05/06（StopRaft 阻塞 / 不重置 deadline） | P2 | 🧊 | 同上；T05 的幂等改造会缓解停机语义，但 RPC 可中断化留 Phase 5 | §6.7 |
| R-TH-07（依赖对象析构顺序） | P1 | 🟡 | 由 T08 的 `RaftDeps` 注释 + T05 生命周期锁收口；`main` 早退路径的 UAF 留 Phase 5 `ReplicaApp` | T05/T08 |
| R-TH-08（指标 lambda 捕获 this 无法注销） | P2 | 🧊 | 由"registry 生命周期包住 server + HTTP 先停"约定；注销句柄留 Phase 5 | §6.7 |
| R13（两套快照安装互斥不一致） | 记录 | 🧊 | doc12 §6-1 明确留到 Phase 6；本计划不合并 | §6.7 |

### 1.3 未完成项 → 任务 ID 速查

| 未完成项 | 任务 |
|---|---|
| 有效回滚基线（R0 已过期） | T01 |
| 全量 CI（Windows + WSL 全量 `ci.sh` + TSan 基线 + flake 基线） | T02 |
| final auditor（00:47 未审计改动的终审 + GO/NO-GO） | T03 |
| R-SNAP-02/03/04（+ B4 回调签名/`reply.term`、R-SNAP-06/08） | T04 |
| B6：`lifecycle_latch_`/幂等/`stopping_`/setter 策略/C15 文件头契约 | T05 |
| B2：客户端消息迁移 + 消费方 include | T06 |
| S4a：`RaftCore` 聚合（含 B5/锁序契约写入 `raft_node.h`） | T07 |
| S4b：所有权转给 `RaftNode`（含线程所有权、构造注入、`LogStore` 所有权） | T08 |
| R-SNAP-07/10、R-INV-06/09、T-03/T-04/T-05/T-15 测试 | T09 |
| R5：lease/ReadIndex/多数派确认（R-INV-11/12/13/14/15） | T14 |
| S5a / S5b / S5c / S5d / S5e | T10 / T11 / T12 / T13 / T15 |
| S6 Facade 定型 + 新测试 + 等价验证 + 文档同步 | T16 |
| Windows B9 | T17 |
| 交付前终审（复验报告，编号 19） | T18 |

---

## 2. 剩余阻塞按优先级（对应用户清单）

> 本节是 08:23 的快照（P0/P1/P2 队列），实际执行结果见 §0.0：P0/P1 已全部完成，T09/T14 未执行。

> 用户清单：全量 CI、final auditor、R-SNAP-02/03/04、S4a/S4b、S5 分批、S6 Facade、Windows B9。
> 本文在该清单上加 **T01（R0b 基线）、T05（B6）、T06（B2）** 三项，理由写在表下。

### P0（未完成则禁止任何源码改动）

| 任务 | 阻塞什么 | 为什么是 P0 | 门禁 / 验收 |
|---|---|---|---|
| **T01** R0b 回滚基线 | 所有后续源码任务 | R0 已过期且覆盖不全（§0.1；doc16 §9 证明 17+8 个文件未被 R0 覆盖），没有有效回滚点就不允许改代码（doc14 B8、doc13 §5.4 R0） | `artifacts/rollback/R0b_20261127/` 的 MANIFEST 全量 `sha256sum -c` OK（≥100 文件，覆盖 doc16 §9.2–§9.4 缺口）；恢复 dry-run 通过 |
| **T02** 全量 CI 基线 | T03 及所有批次 | 没有任何"当前代码是绿的"证据：Windows 构建落后 2 小时、TSan 过期、新测试未跑；没有基线就无法判断后续失败是回归还是既有问题（doc14 §1.4、doc15 §8.1） | `bash scripts/linux/ci.sh`（**非 --quick**）`RESULT: PASS`；TSan 0；ASan/UBSan 0；coverage ≥79.0%；Windows 全量构建 0 error、可运行 target 全绿（B9 与 POSIX-only 例外登记） |
| **T03** final auditor A（终审报告，建议编号 18） | T04–T08（S4 前） | 00:47 未审计改动 + 23:40 后未跑测试 + doc14 只审到 22:41；在未审计的代码上继续改 = 错上加错（本计划 §0.2） | `docs/整合/18_Phase4终审.md` 存在；8 个审核问题逐条有 `file:line`/命令证据；明确 GO/NO-GO；发现的 P0 已映射到任务；源码 SHA 前后不变 |

> **T01/T02 可并行**（写范围不相交）；**T03 依赖 T02**（需要 CI 证据）。

### P1（进入 S4 前必须完成，按执行顺序）

| 任务 | 阻塞什么 | 依据 | 门禁 / 验收 |
|---|---|---|---|
| **T04** R-SNAP-02/03/04 + B4 回调契约 | S4b、S5b | doc14 B7（P2 但列在 S5b 前必须）、doc15 C15-5/C15-7、用户清单第 3 项。在机械搬迁前修掉 install 路径的行为缺陷，避免"搬移 + 修 bug"混在一个 diff 里 | 每项独立 commit + 先红后绿测试（T-06/T-07/T-08）；Windows+Linux 快照相关 target 全绿；TSan snapshot 组 0 |
| **T05** B6 生命周期加固 + C15 契约落地 | S4b（线程所有权）、S6 | doc14 B6（P1，S4a/S4b 前必须）、doc15 C15-6/C15-8/§6.6 第 3 项。线程/生命周期是 S4b 唯一的"非算法风险" | T-11（Shutdown ≤2s）、T-12（幂等/不可重入）、T-14/T-LK-01（无 ABBA）、T-LK-06；quick CI PASS；TSan |
| **T06** B2 消息头收尾 | S5d（`RaftNode::Propose/Query` 返回值需要 `raft_messages.h` 类型） | doc14 B2（P0，doc12 §4-R4 硬前置）、doc12 步骤 2 未完成部分 | 全量编译；wire 编码零变化（golden 比对）；quick CI PASS |
| **T07** S4a（`RaftCore` 聚合） | S4b | doc12 步骤 4a；用户清单第 4 项 | 全 target 编译（Windows+Linux）；39 target quick CI 全绿；TSan 0；人工 diff 审查"只有 `raft_core_.` 前缀 + 声明移动" |
| **T08** S4b（所有权迁移） | S5a | doc12 步骤 4b；用户清单第 4 项；doc14 §7.2"机械但非零" | quick CI + TSan + T-LK-06 + `symmetric_raft_test` + `multi_node_test` ×10 + `verify_p4/p5`；`grep` 只有一处 mutex 保护 `RaftState` |

### P2（S5 前必须 / 可与 S5 交错）

| 任务 | 说明 | 依据 |
|---|---|---|
| **T09** S5 前置正确性（R-SNAP-07/10、R-INV-06/09、T-03/T-04/T-05/T-15） | S5b 会把带缺陷的 `Apply/TakeSnapshot/install` 搬进新类；doc14 B7 明确"S5b 前必须修" | doc14 B7、doc15 C15-5/C15-7、doc13 §5.2 |
| **T14** R5 lease/ReadIndex 校验（R-INV-11/12/13/14/15） | doc14 §7.1 把 R5 列为 S5 进入条件之一；用户清单未列，**建议纳入**；若 lead 决定不做，必须在 doc17 回填"豁免 + 理由"，且 S5d 验收不得声称 ReadIndex/lease 安全 | doc13 §3.4/§3.5、doc14 §7.1、doc15 §6.1 |
| **T10** S5a | 观测/配置/租约迁移 | doc12 步骤 5a |
| **T11** S5b | 持久化/commit/apply/GC/v1 install/恢复迁移 | doc12 步骤 5b |
| **T12** S5c | follower 入站迁移 | doc12 步骤 5c |
| **T13** S5d | leader 循环与客户端路径迁移（最大一批，最后） | doc12 步骤 5d |
| **T15** S5e | 解散 `RaftCore` | doc12 步骤 5e |
| **T16** S6 Facade 定型 + 单测 + 全量等价验证 + 文档收口 | 用户清单第 6 项 | doc12 步骤 6 |

### 并行轨（不占关键路径）

| 任务 | 说明 | 依据 |
|---|---|---|
| **T17** Windows B9 | 只改 `snapshot_store.cpp` 的同步方式；与 S4/S5 文件集不相交，可全程并行；但必须在 S6 的 Windows 全绿验收前闭环 | doc14 B9；用户清单第 7 项 |

### P3（交付前）

| 任务 | 说明 |
|---|---|
| **T18** final auditor F（终审复验报告，建议编号 19）+ 交付判定 | 复验 S6 之后的全量证据，签署/拒绝 Phase 4 RaftNode 拆分"完成"（用户清单第 2 项的最终形态；若只需一次审计，可把 T18 合并进 T16 验收，但 Gate-A 终审报告（建议编号 18）仍必须存在；若 18/19 编号已被并行任务占用则顺延，交付时以 `docs/整合/` 实际最大编号 +1 为准） |

> 为什么加 T01/T05/T06：doc14 §8 的 B8（回滚基线）、B6（生命周期）、B2（消息头）是"S4 前必须"的 P0/P1 项，
> 且 doc15 §6.6 的第 1–6 项检查清单与 T04/T05/T06 一一对应。用户清单只列了主要交付物，**这三项不是新增范围，
> 是同一批阻塞的拆细**。

---

## 3. 任务卡（执行规格）

> **任务卡按执行顺序排列，不按编号排序**：T09（S5 前置正确性）与 T14（R5，编号顺延但优先级更高）
> 排在 T10–T13 之前，因为 §4.1 的主链要求它们先于 S5 落地；T17（B9）是可并行的旁挂任务，
> 放在 S6 之前以便 T18 复验时 Windows 已全绿。任务编号只作引用，不代表执行顺序。
>
> 通用约定：
> - **写范围**是硬边界：任务结束后 `git diff` 不可用，用 `sha256sum` 对"写范围之外的文件"做 guard 校验，
>   任何越界修改都必须在 MANIFEST 里登记理由，否则该 commit 不予验收。
> - **回滚点**命名 `R<n>_<date>`；每任务开始前建基线，结束后建"after"基线并生成 `patch`（见 §9.1）。
> - **验收测试**统一给出"命令模板 + 预期"；平台写 `Win`/`Linux`；Linux 命令默认在 WSL `/home/administrator/bustub`
>   （先跑 `scripts/windows/sync_to_wsl.ps1`，再 `cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo`）。
> - **估时**按单人日，含自测与证据整理，不含等待 CI。

### T01 基线固化 R0b 【P0，0.5h】

- **角色**：`baseline-keeper`（只写 `artifacts/`；不得写源码/构建目录）
- **输入**：当前工作区、`artifacts/rollback/R0_20261127/MANIFEST.md`（格式参考）、**doc16（[16_Phase1-4修改文件清单.md](16_Phase1-4修改文件清单.md)）§1.3/§9**（R0 后 4 文件变化、R0 未覆盖 17 个新增 + 8 个修改文件）、doc13 §5.4、doc14 §8-B8
- **写范围**：`artifacts/rollback/R0b_20261127/**`（新目录）
- **动作**：
  1. 复制"写集闭包"（后续任务可能碰到的全部文件）：`src/include/replication/{tcp_transport.h,raft_node.h,raft_state.h,raft_messages.h,snapshot_service.h,state_machine_host.h,in_memory_raft_transport.h,faulty_raft_transport.h,client_transport.h,tcp_client_transport.h,raft_transport.h,rpc_metrics.h}`、`src/replication/{tcp_transport.cpp,raft_node.cpp,snapshot_service.cpp,state_machine_host.cpp,snapshot_store.cpp,snapshot_file.cpp,file_util.cpp,replicated_wal.cpp,CMakeLists.txt}`、`src/include/bustub_replica/*`、`src/bustub_replica/*`（doc16 §9.2 的 Phase 1–3 新增文件 + doc16 §9.4 的 8 个被修改文件）、`test/recovery/*.cpp`、`test/replica/*.cpp`、`tools/{bustub-replica,bustub-sql-client,raftctl,replicationd}/*`、`scripts/linux/{ci.sh,check_layers.sh}`、`docs/整合/{00_总纲.md,11_Phase1-6检查与剩余问题.md,12_RaftNode拆分方案.md,13_RaftNode风险审查.md,14_Phase4已完模块审核.md,15_Raft锁序与线程契约.md,16_Phase1-4修改文件清单.md,17_Phase4后续执行计划.md}`。
  2. `MANIFEST.md`：基线时间、文件数、每文件 SHA256 + 字节数、**guard 哈希**（本次不复制但必须保持不变的：`CMakeLists.txt`（根/各子目录）、`third_party/` 不动）、恢复命令、与 R0 的差异说明（哪 4 个文件变了、为什么；R0 未覆盖的 17+8 文件清单与补足说明）。
  3. 交叉校验：按 doc16 §9.5，R0 的 7 个"逐字节未变"文件（`raft_node.h`、`raft_state.h`、`state_machine_host.h`、`raft_node.cpp`、`state_machine_host.cpp`、`src/replication/CMakeLists.txt`、`scripts/linux/ci.sh`）应与 R0 MANIFEST 一致；4 个变化文件应与 doc16 §1.3 的 SHA256 一致。
  4. 恢复 dry-run：复制到临时目录 + `sha256sum -c` 全 OK + 与原目录 `diff -r` 无差异。
- **验收**：MANIFEST 里 `sha256sum -c` 全 OK；distinct 文件数 ≥ 100（覆盖 doc16 §9.2–§9.4 的缺口）；恢复 dry-run 通过；不修改任何非 `artifacts/` 文件。
- **回滚点**：本任务不写源码，回滚 = `rm -rf artifacts/rollback/R0b_20261127`（不影响工作区）。
- **依赖**：无。**并行**：可与 T02 同时进行（但 T02 若改 `ci.sh`，要在本基线的 MANIFEST 里登记差异）。
- **产出**：`artifacts/rollback/R0b_20261127/MANIFEST.md` + `files/`。

### T02 全量 CI 基线 【P0，0.5–1 天】

- **角色**：`ci-runner`（只跑构建/测试、只写构建目录与 `artifacts/ci/`；**不得改 `src/`/`test/`/`CMakeLists.txt`**；
  允许改 `scripts/linux/ci.sh` 的 `TARGETS` 一行）
- **输入**：工作区、`scripts/windows/sync_to_wsl.ps1`、`scripts/linux/{ci.sh,build.sh}`、`test/CMakeLists.txt:5`（GLOB 说明）、doc12 §2.0、doc15 §8.1–8.6、§0.1 的构建状态
- **写范围**：`scripts/linux/ci.sh`（仅 `TARGETS` 加 `log_recovery_test`）、Windows `build/`、WSL `build-linux/`（及其 `build-asan/build-tsan/build-ubsan/build-cov` 派生目录）、`artifacts/ci/20261127_baseline/**`
- **动作（按顺序）**：
  1. **Windows**：`cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo`（重新 configure，保证 23:40/00:47 的测试与源码进入构建）→ `cmake --build build -j8` → 跑 39 个可运行 test（`--gtest_brief=1`）；记录 B9 红测（`chunked_snapshot_test` 4/5）与 POSIX-only skip 清单；构建 3 个工具（`bustub-replica`、`bustub-sql-client`、`raftctl`）。
  2. **WSL**：`wsl -d Ubuntu` 启动；用 `scripts/windows/sync_to_wsl.ps1` 同步（目标 `/home/administrator/bustub`，已抽查同步一致）；`cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo`（**必须重配**，新测试文件才会生成 target）→ `bash scripts/linux/ci.sh --quick` 先快速排障。
  3. 修 `ci.sh`：`TARGETS` 补 `log_recovery_test`（39 个测试文件的最后一个缺口）→ 重配 → 复跑。
  4. **全量**：`timeout 7200 bash scripts/linux/ci.sh`（非 quick：p4/p5 drills、ASan、TSan、UBSan、Valgrind、coverage、stress）；逐 target 加 `timeout` 防挂起（可在临时包装脚本里做，不改仓库脚本）。
  5. **flake 基线**：`multi_node_test` ×20、`multi_node_test.LeaderNoopCommitsBeforeRead` ×10、`tcp_robustness_test` ×10、`symmetric_raft_test` ×3，记录失败率（doc13 §5.3 第 3 条要求）。
  6. 证据归档到 `artifacts/ci/20261127_baseline/`：`summary.md`（每阶段 PASS/FAIL + 数字）、`ci_stdout.log` 摘要、`tsan_warnings.txt`、`coverage.txt`、`windows_summary.md`；原始 `/tmp/ci_*.log` 只保留失败项与摘要。
- **验收**：`RESULT: PASS`（全量）；`grep -l "WARNING: ThreadSanitizer"` 无输出；ASan/UBSan 无 `ERROR`/`runtime error`；coverage `src/replication/*` 行覆盖率 ≥ **79.0%**（doc13 §5.3 第 6 条）且不显著低于 doc11 §8 基线（3982/5039）；39 个 test 文件均有"已跑"记录（Windows 侧登记 POSIX-only skip）；flake 基线表完整。
- **若失败**：**不修业务逻辑**；记录失败日志、最小复现、归因（T04/T05/T09 或"新发现"），作为 T03 的输入；本任务只有在
  "PASS 或失败已全部归因到后续任务"时才允许关闭，T03 的 GO/NO-GO 由 auditor 判。
- **回滚点**：`ci.sh` 单行可回滚；构建目录可删；不产生源码改动。
- **依赖**：无。**并行**：与 T01 同时；Windows（本机）与 WSL（另一执行环境）可同时跑，注意本机 CPU/内存。
- **产出**：CI 基线证据包 + `ci.sh` 的 39-target 版本。

### T03 final auditor A（Phase 4 当前状态终审）【P0，0.5–1 天】

- **角色**：`final-auditor`（**只读**：不写 `src/`/`test/`/`scripts/`；只写 `docs/整合/18_Phase4终审.md` 与 `artifacts/ci/…/audit/`）
- **输入**：doc12/13/14/15、**doc16（修改文件清单，用于 Q1 的 R0→当前对账）**、当前源码、`artifacts/rollback/R0*/MANIFEST.md`、T02 的全部 CI 证据、doc14 的审核格式（§1.4 证据缺口 / 附录 B 哈希 / 附录 C 根因复现）
- **写范围**：`docs/整合/18_Phase4终审.md`（新）、`artifacts/ci/20261127_baseline/audit/**`
- **必答的 8 个问题**（每条结论必须有 `file:line` 或命令输出）：
  - **Q1 未审计改动的越界性**：00:47–00:48 的 6 处改动（`SetMetrics` 锁外、`install_base` max、`InstallSnapshotChunk` 加 `apply_latch_`、`ApplyCommitted` 加 `apply_mutex_`、`snapshot_service.*` 注释、`tcp_transport.h` 注释）是否都落在 doc14/doc15 的"允许范围"内？有无计划外行为变化？
  - **Q2 P0 覆盖与残留**：9/9 higher-term 路径是否仍全部走 `StepDownLocked`？`on_higher_term`/`adopt_leader` 残留（B4/`R-SNAP-02`）现状与风险级别？v1 `InstallSnapshot` 无 term 的协议缺口是否仍只影响 legacy 路径？
  - **Q3 单一真相**：S1/S3 的 grep 证据是否仍成立？`current_term_committed_` 的 7 条降级路径是否都已并入 `BecomeFollowerLocked`？`raft_state_`/`current_term_committed_`/`lease_*` 的写点是否全部在 `latch_` 内？
  - **Q4 S2 接线与 clamp**：纯函数接线后的行为变化（`AdvanceCommitIndex` 的 clamp、`ResetElectionDeadline` 的非法配置钳制、RNG 流不等价）是否已被记录/接受？`raft_node.h:84-86` 的多数派公式注释错误是否要随 S4 修正？
  - **Q5 锁/线程/快照风险**：按 doc15 §6.1 的 LK15-01..16 与 doc14 §6.3 的 R-* 表逐条更新状态；特别复核新加 `apply_mutex_` 的 4 条合法边是否有反向路径（`latch_ → apply_mutex_` 禁止）、`install_base` 的 `max()` 是否把 `persisted_index_` 抬高到 WAL 实际未持久的位置（会不会与 `persisted_index_` 的语义冲突）。
  - **Q6 测试与证据是否充分**：39 个测试文件与 38/39 个 CI target 的对应；6 个新 P0 用例是否真的跑过；`build-tsan` 是否覆盖 S4 基线 12 target；Windows 已知红/POSIX skip 是否被正确登记为"不可作为验收"。
  - **Q7 B1–B10 状态表**：按 doc14 §8 的 B 表逐条给"已修/部分/仍开放 + 证据"，与本文 §1.1 对账；发现本文声明与代码不符时以代码为准，并在报告里列出。
  - **Q8 S4 门禁判定**：综合 T01/T02/T03 结果与 B 表，给出 **GO / 条件性 GO / NO-GO**；NO-GO 时必须给出"阻塞项 → 任务 ID"映射。
- **验收**：报告存在；每结论带证据；**审核前后 12+ 核心源码 SHA256 一致**；报告含"证据缺口"与"假绿"清单；lint_docs 通过；GO/NO-GO 明确。
- **回滚点**：删 `docs/整合/18_Phase4终审.md` 即可（无源码影响）。
- **依赖**：T02（CI 证据）；只读，可与 T01 并行。
- **产出**：`docs/整合/18_Phase4终审.md`（含附录：源码哈希、命令记录、风险状态表、门禁结论）。

### T04 R-SNAP-02/03/04 + B4 回调契约 【P1，1–1.5 天】

- **角色**：`snapshot-contract-fixer`（快照/install 文件族 owner）
- **输入**：doc13 §4.3（R-SNAP-01..10 原文）、doc13 §4.4 契约、doc13 §5.2 的 T-06/T-07/T-08；doc14 §3.2–3.3；doc15 C15-5/C15-7、§6.1 LK15-07；源码 `snapshot_service.{h,cpp}`、`tcp_transport.cpp`（SnapshotContext 构造区 1116-1207、`InstallSnapshot` 1570、`InstallSnapshotChunk` 1555、`install_base` 1179-1195）
- **写范围**：`src/include/replication/snapshot_service.h`、`src/replication/snapshot_service.cpp`、`src/replication/tcp_transport.cpp`（**仅** SnapshotContext lambda 区 + `install_base` + `InstallSnapshotChunk` + `InstallSnapshot` 相关注释）、`src/include/replication/tcp_transport.h`（仅注释）、`test/recovery/{chunked_snapshot_test.cpp,fault_injection_test.cpp,snapshot_state_test.cpp}`
- **改动清单（每项独立 commit，可单独回滚）**：
  - **C1（R-SNAP-02）** 减少 hard-state fsync：`adopt_leader` 只在 `offset == 0` 或 term 变化时调用（在 `SnapshotService` 内缓存"本 stage 已 adopt 的 term"），失败路径先 `reply.term = current_term()` 再 return；补测试 T-08（1MB 快照的 hard-state 写次数 ≤ 2）。
  - **C2（R-SNAP-03 + R-SNAP-08）**：`install_base` 检查 `wal_writer_->ResetAtBase(...)` 返回值；失败时 `persist_errors_++`、`reply.success=false`、不推进 `SetPosition`，并记录 `install_fail` 日志；测试 T-07（fake `WalStorage` 让 `Truncate/Reset` 失败 → `success==false && PersistErrors()>0`）。
  - **C3（R-SNAP-04）**：调整 `InstallChunk` 结束段顺序为 **restore/校验成功 → install_base → 最后 publish**（或不改 publish 顺序、但 Restore 失败时删除刚 publish 的世代并回滚内存 base）；保证"重启后不会出现 store 里有一份装不上的快照"；测试：注入 Restore 失败 → 重启 `RecoverFromWal` 仍成功（或 `LatestIndex()` 不前移）。
  - **C4（B4-1，`on_higher_term`）**：`SnapshotContext::on_higher_term` 改为 `std::function<bool(int)>`；lambda 返回 `StepDownLocked` 结果；`SnapshotService::SendToPeer` 在更高 term 分支若拿到 false → `persist_errors++` 并让本轮发送返回 false；同步 `snapshot_service.h` 类型与所有赋值点。
  - **C5（B4-2）**：`adopt_leader` 失败必须带出 follower 的更高 term（并入 C1 的实现，不单独重复改）。
  - **C6（R-SNAP-07）**：在 `snapshot_service.h` 文件头写"13 个回调的锁上下文契约表"（照 doc15 §3.4：回调名 / 调用时 service 持锁 / 允许的锁级别 / 是否允许阻塞 / 禁止回调 service 公有方法），并把 `install_base` 的"只前进不回退"契约写在 `snapshot_service.h` 与 `tcp_transport.h` 双处。
  - **C7（可选，R-SNAP-05/06）**：staging 键改 `(term, last_index)`、早退 `installed=true` 的语义注释；若改动成本 >0.5h，拆为独立任务/记录豁免。
- **验收测试**：`raft_p0_regression_test`、`chunked_snapshot_test`（Win 5/5 且 Linux 6/6）、`snapshot_test`、`snapshot_state_test`、`compaction_test`、`fault_injection_test`、`crash_matrix_test`、`durability_test` 全绿；新增用例**先红后绿**（把红测日志存 `artifacts/ci/fix-r-snap/`）；TSan：`chunked_snapshot_test`、`snapshot_state_test`、`durability_test` 0 警告；无 wire/disk 格式变化（`SnapshotStore` MANIFEST version 与 `snapshot_state_test` 的旧格式迁移用例不变）。
- **回滚点**：`R1_before`（T01 的 R0b 即可）→ 完成后 `R1_after`；`patches/R1-C1..C6.patch`。回滚 = 拷回 `R1_before` 对应文件。
- **依赖**：T03 GO、T01。**并行**：可与 T17 并行（T17 只写 `snapshot_store.cpp`）；**不得**与任何写 `tcp_transport.cpp`/`snapshot_service.*` 的任务并行。
- **估时**：1–1.5 天。

### T05 B6 生命周期加固 + C15 锁序契约落地 【P1，1–1.5 天】

- **角色**：`lifecycle-owner`
- **输入**：doc13 R-TH-01/02/03/07、R-LK-05；doc14 §8-B6；doc15 §5.4/§5.5、C15-2/3/4/6/8、§6.1 LK15-12/13/15、§6.6 第 3–4 项；源码 `Start`（:1215）、`Stop`、`StartRaft`（:1795）、`StopRaft`（:1803）、`Shutdown`（:1810）、setter 区、`tcp_transport.h` 文件头
- **写范围**：`src/include/replication/tcp_transport.h`（lifecycle 成员/状态枚举 + 文件头锁序契约段 + setter 注释）、`src/replication/tcp_transport.cpp`（生命周期函数 + 入口快速失败）、`test/recovery/{replication_protocol_test.cpp,tcp_robustness_test.cpp,metrics_test.cpp}`
- **改动清单**：
  - **C1** `lifecycle_latch_` + `enum class Lifecycle { kStopped, kStarting, kRunning, kStopping }`：`Start/Stop/StartRaft/StopRaft/Shutdown` 全部幂等、不可并发；`Start()` 二次调用语义明确（建议返回 false + warning，不 abort）；`Stop()` 后不可重启（记录并测试）；不得在 worker/raft/快照/HTTP 线程内调用（文档 + 检测日志）。
  - **C2** `stopping_` 标志：`Shutdown` 先置位；`Propose/Query/ReplicateOnce` 入口快速失败（返回 `not_leader`/`failed`，不再阻塞 10s/发 RPC）。
  - **C3** setter 策略（R-LK-05）：保留"运行期调用"的兼容性（`chunked_snapshot_test.cpp:405` 有 Start 后 `SetTransport`），但加 lifecycle 检查 + warning 日志；**不做 assert-only**（doc14 B6 明令）。
  - **C4** 文件头锁序契约：照 doc15 C15-2/3/4 写"4 条有序边 + 7 条禁止反向边 + `latch_` 临界区禁令（含 `PersistHardStateLocked` 与 `log_append_latch_` 两条例外）+ 9 条释放后重取结构 + 时序常量表"；删/改过期注释。
  - **C5** 测试：T-11（blackhole peer + inflight Propose，`Shutdown` ≤2s）、T-12（幂等/不可重入/二次 Start）、T-14 + T-LK-01（`SetMetrics` 与 `/metrics` 并发不死锁，`timeout` 判挂起）、T-LK-06 子用例（并发 Stop/StartRaft、worker 内 Shutdown 拒绝/记录）。
- **验收**：上述用例全绿（先记录 T-11/T-14 当前为红/挂）；`replication_protocol_test` 原有 9 用例语义不变；quick CI PASS；TSan 上述 3 target 0；公共 API 签名不变（`Start/Stop/Shutdown` 返回类型保持现状，除非新增内部枚举）。
- **回滚点**：`R2_before` = `R1_after`；完成后 `R2_after` + `patches/R2-C*.patch`。
- **依赖**：T04（同文件串行）。**并行**：可与 T17 并行。
- **估时**：1–1.5 天。

### T06 B2 消息头收尾 【P1，0.5 天】

- **角色**：`messages-migrator`
- **输入**：doc12 步骤 2（消息归属表）、doc14 §8-B2、doc12 §4-R4；源码 `raft_messages.h`、`tcp_transport.h:51-107`、`in_memory_raft_transport.h`、`snapshot_service.cpp:14`、`client_transport.h`、`tcp_client_transport.h`、`replicated_wal.cpp:20`、`sql_replica_service.h`
- **写范围**：`src/include/replication/raft_messages.h`、`src/include/replication/tcp_transport.h`（只删 4 个客户端结构体）、`src/include/replication/{in_memory_raft_transport.h,client_transport.h,tcp_client_transport.h}`、`src/replication/snapshot_service.cpp`
- **动作**：把 `ProposeRequest/Reply`、`QueryRequest/Reply` 搬到 `raft_messages.h`；`in_memory_raft_transport.h`、`snapshot_service.cpp` 改 include（后者理论上已只需 `raft_messages.h`）；`client_transport.h`/`tcp_client_transport.h` 仍需要 `PeerFaults*/TakeSnapshotReply/Sql*`，保留 `tcp_transport.h` include 并加 TODO（doc12 建议的 `replica_messages.h` 留 Phase 5/6，不在本任务扩范围）；**不动** `Encode*/Decode*` 与任何 wire 逻辑；确认 `raft_node.h` 不 include `tcp_transport.h`。
- **验收测试**：Windows + Linux 全量编译；`wire` golden 不变（`replication_protocol_test` 的 round-trip 用例全绿）；`raft_node_test`/`transport_port_test` 全绿；`grep "struct ProposeRequest" src/include/replication/tcp_transport.h` 无命中；quick CI PASS。
- **回滚点**：`R3_before` = `R2_after`；`R3_after` + patch。
- **依赖**：T05（同文件串行）。**并行**：无（`tcp_transport.h` 仍被 T07 使用，必须串行）。
- **估时**：0.5 天。

### T07 S4a：`RaftCore` 聚合打包 【P1，0.5–1 天】

- **角色**：`s4-migrator`
- **输入**：doc12 步骤 4a + §1.3 字段表 + §4-R1/R3；doc14 §7.2/§7.3；doc15 C15-1/C15-2；源码 `tcp_transport.h:360-564`（Raft 字段区）、`tcp_transport.cpp`、`raft_node.h`
- **写范围**：`src/include/replication/raft_node.h`（新增 `struct RaftCore` + 文件头锁序/契约段）、`src/include/replication/tcp_transport.h`（搬走字段、加 `RaftCore raft_core_`、留注释）、`src/replication/tcp_transport.cpp`（机械替换）
- **拆分（两个 commit）**：
  - **S4a-1**：在 `raft_node.h` 定义 `struct RaftCore`，字段名与 `ReplicaServer` 现有成员**完全一致**，包含：`latch_`、`apply_latch_`、`apply_mutex_`、`log_append_latch_`、`log_`、`commit_index_`、`persisted_index_`、`last_applied_`、`wal_base_index_`、`persist_errors_`、`raft_state_`、`next_index_`、`match_index_`、`last_ack_`、`election_deadline_`、`leader_since_`、`last_round_`、`cluster_ports_`、`transport_`、`current_term_committed_`、`lease_*`、`heartbeat_ms_`、`election_timeout_ms_`、`raft_thread_`、`raft_stop_`、Raft 指标对象（`appends_total_` 等 Counter/Histogram）。**不搬**：`id_/port_/bind_address_/wal_storage_/snapshot_file_/hard_state_/wal_writer_/state_machine_host_/snapshot_service_/sql_handler_/snapshot_store_/connections_/workers_/requests_` 等网络/装配/SQL 字段（doc12 §1.3 的"明确不搬"清单）。
  - **S4a-2**：`ReplicaServer` 增加成员 `RaftCore raft_core_;`（声明位置在用到它的方法之前）；把全文件 `latch_`/`log_`/... 引用机械替换为 `raft_core_.x`（doc12 估算约 250 处）；**不改任何控制流**。
  - 在 `raft_node.h` 文件头写入：doc15 C15-2 的偏序、C15-3 禁令与两条例外、C15-4 的释放后重取、时序常量不可改、B5 取舍（`log_append_latch_` 覆盖 fsync 是**有意**的，不得撤锁）、R13（两套 install 互斥**不在 S4 合并**）。
- **验收**：Windows `cmake --build build -j8` 0 error；Linux 全 target 构建（`cmake --build build-linux -j$(nproc)`）；39 target quick CI 全绿；TSan 基线 12 target 0；**人工 diff 审查**：每个 hunk 只能是"字段声明搬移 + `raft_core_.` 前缀"，不得出现 if/else 顺序、临界区范围、常量变化；`tcp_transport.h` 字段区减少约 60 行；`ReplicaServer` 公有方法数不变。
- **回滚点**：`R4a_before` = `R3_after`；`R4a_after` + `patches/R4a-1.patch`、`patches/R4a-2.patch`；单 revert S4a-2 可回到"字段仍由 Facade 直接持有"。
- **依赖**：T06。**并行**：S4a 期间只有 T17 可并行（文件不相交）。
- **估时**：0.5–1 天。

### T08 S4b：所有权转给 `RaftNode` 【P1，1–2 天】

- **角色**：`s4-migrator`
- **输入**：doc12 步骤 4b + §1.2/§1.4；doc14 §3.2/§5.5/§7.2；doc15 C15-1/6/8；源码（T07 产物）
- **写范围**：`src/include/replication/raft_node.h`（`RaftConfig`/`RaftDeps`(6)/`RaftMetrics`/`RaftView`/`MutableCore`/`friend`/线程成员）、`src/replication/raft_node.cpp`、`src/include/replication/tcp_transport.h`、`src/replication/tcp_transport.cpp`、`test/replica/raft_node_test.cpp`（适配新构造）
- **拆分（4 个 commit，每个可编译可测）**：
  - **S4b-1 接口扩展**：`RaftNode` 改为 `RaftNode(RaftConfig config, RaftDeps deps, RaftMetrics metrics)` + 内部 `RaftCore core_`；`RaftDeps` 扩到 6 个（`transport/wal_writer/hard_state/snapshot_file/state_machine_host/snapshot_service`）+ 说明生命周期借用；`RaftMetrics` 借指针覆盖 12 个指标 + `persist_errors`；**`LogStore` 改为 RaftNode 自有值成员**（删除 `LogStore &log_` 构造），`RecoverFromWal` 的"复制日志尾部"接口预留（`RestoreLog(base, term, tail)` 在 S5b 实现，本步只占位声明/空实现则不可，需在方法体内实现与原 `RecoverFromWal` 一致的拷贝语义）；适配 `raft_node_test`。
  - **S4b-2 所有权切换**：`ReplicaServer` 增加 `std::unique_ptr<RaftNode> raft_node_;`（声明**先于** `RaftCore &raft_core_`）→ `RaftCore &raft_core_` 绑定 `raft_node_->MutableCore()`；构造函数先建 node；删除 `ReplicaServer` 中已搬走的字段声明；`MutableCore()` private + `friend class ReplicaServer`。
  - **S4b-3 线程所有权**：`raft_thread_/raft_stop_` + `RaftLoop` 的启动/停止逻辑迁入 `RaftNode`（使用 T05 的 `lifecycle_latch_`/幂等语义）；`ReplicaServer::StartRaft/StopRaft` 变成一行转发；`Shutdown` 顺序注释同步（停外部写线程 → HTTP 停 → `RaftNode::Stop` → `Stop` → `WalWriter::Stop`）；`stopping_` 留给 Facade（Server 网络层），RaftNode 用自身 stop。
  - **S4b-4 setter 双写/指标**：`SetTransport/SetStateMachine/SetSnapshotStore/SetHardState/SetSnapshotFile/SetWalStorage` 在原有赋值外同步 node 的 deps（**唯一双写入口**，加注释）；`SetMetrics` 时把 Counter/Histogram 地址交给 node（`SetMetrics(RaftMetrics)`），保证注册指针地址稳定、RaftNode 不重建；`SetClusterPorts` 同步 node config（勿丢 `InvalidateLeaseLocked`/deadline 初始化——doc14 §5.5 的接线陷阱）。
- **验收**：quick CI + TSan；T-LK-06；`symmetric_raft_test`、`multi_node_test`×10、`verify_p4.sh`、`verify_p5.sh SOAK_SECONDS=60`；ASan 无 USE/AF（`build-asan` 跑 durability/chunked）；Windows 全构建；`grep -c "std::mutex" tcp_transport.h` 只剩 Server 自有的网络/连接锁；全仓只有一处 mutex 保护 `RaftState`（`raft_core_.latch_`）。
- **回滚点**：`R4b_before` = `R4a_after`；`R4b_after` + 4 个 patch；失败可整体回退到 S4a 状态（S4a 可保留）。
- **依赖**：T07 + T05（lifecycle 必须已落地）。**并行**：仅 T17。
- **估时**：1–2 天。

### T09 S5 前置正确性（R-SNAP-07/10、R-INV-06/09、T-03/T-04/T-05/T-15）【P2，1–1.5 天】

- **角色**：`s5-prereq-fixer`
- **输入**：doc13 R-LK-07/R-SNAP-07/10/R-INV-06/08/09、§5.2 的 T-03/T-04/T-05/T-15；doc14 B7；doc15 C15-5/§6.5；T08 后的源码（`RaftCore` 在 `RaftNode` 内）
- **写范围**：`src/include/replication/snapshot_service.h`、`src/replication/snapshot_service.cpp`、`src/replication/tcp_transport.cpp`（`TakeSnapshot`/`ApplyCommitted`/`MajorityIndexLocked`/`Propose` 失败回滚）、`src/include/replication/tcp_transport.h`（注释）、`test/recovery/{snapshot_state_test.cpp,log_replication_test.cpp,durability_test.cpp,append_batch_test.cpp}`（或新增 `test/recovery/apply_exactly_once_test.cpp`，需重新 configure）
- **改动清单**：
  - **C1（R-SNAP-10）**：`TakeSnapshot` 的"读 `last_applied`+`term_at` → 序列化/落盘"必须与 `ApplyCommitted` 的 apply 串行。实现方式（**需 lead 在 §7-D5 拍板，默认方案 a**）：(a) `SnapshotContext` 增加 `apply_guard` 回调，`ReplicaServer` 传入"取 `apply_mutex_` 后执行 fn"的 lambda；`TakeSnapshot` 在 `apply_guard` 内完成读标号+序列化+Save（`take_latch_ → apply_guard(apply_mutex_) → latch_`，禁止反向）；(b) 把 `TakeSnapshot` 的编排移回 Facade（与 S3 抽出的方向相反，不推荐）。验收 T-05（非幂等状态机 + 并发快照 100 次）。
  - **C2（R-INV-09 + R-INV-06）**：`MajorityIndexLocked` 的 self 进度改用 `persisted_index_`（或 `std::min(LastIndex(), persisted_index_)`）；`Propose`/no-op 的 WAL 失败分支 `log_.TruncateFrom(index)` 回滚；测试 T-15（单节点 + fake `WalWriter` 失败 → `CommitIndex` 不前进、`Propose` 失败）。
  - **C3（R-INV-08 测试）**：T-04 非幂等计数器状态机 + 多线程并发 `Propose`：`counter == CommitIndex()` 且 `LastApplied == CommitIndex`。
  - **C4（P0-2 测试）**：T-03 并发 Propose（4 线程 × 200 条）+ Shutdown + 新 server 恢复对账；`--gtest_repeat=10` 提高命中率（可参数化到 CI 外压力测试）。
  - **C5（R-SNAP-07）**：若 T04 的 C6 未完成，补全 13 回调契约表（反之只复核）。
- **验收**：T-03/T-04/T-05/T-15 全绿（记录先红证据）；`snapshot_state_test`/`chunked_snapshot_test`/`compaction_test`/`durability_test`/`crash_matrix_test` 全绿；TSan 0（尤其 `snapshot_state_test`/`durability_test`/`append_batch_test`）；无死锁（T-LK-05 并发 100 次）；quick CI PASS。
- **回滚点**：`R5pre_before` = `R4b_after`；`R5pre_after` + `patches/R5pre-C*.patch`。
- **依赖**：T08。**并行**：仅 T17；本任务与 T10–T15 全部串行（同一文件族 + 锁语义）。
- **估时**：1–1.5 天。

### T14 R5：lease / ReadIndex / 多数派确认校验 【P2，0.5–1 天；建议纳入】

- **角色**：`readindex-fixer`
- **输入**：doc13 §3.4/§3.5（R-INV-11/12/13/14/15）、§5.2 的 T-09/T-10、§3.6 不变量表；doc14 §7.1-R5；T09 后源码；`multi_node_test.cpp`（POSIX-only）
- **写范围**：`src/replication/tcp_transport.cpp`（`Query`/lease setter/`ReplicateOnce`/`StartElection` 的多数派判定）、`src/include/replication/tcp_transport.h`（setter 返回/注释）、`test/recovery/multi_node_test.cpp`（新增 T-09/T-10 用例）
- **改动清单**：C1 lease 参数校验（`lease_duration + max_clock_drift + heartbeat < election_timeout`，不满足则拒绝开启并告警；`LeaseValid` 同断言）；C2 ReadIndex ack 改为"`reply.term == term` 且多数派"，`reply.term < term` 不计；C3 抽公共 predicate（`QuorumAckedInCurrentTermLocked`）供 lease/check-quorum/ReadIndex 三处复用；C4 R-INV-12 注释、R-INV-13 用 `peer == id_` 判定；C5 测试 T-09（非法 lease 配置被拒）、T-10（伪造 peer 回包 term/success → `Query.success==false`）。
- **验收**：T-09/T-10 绿；`multi_node_test` 全绿 + `LeaderNoopCommitsBeforeRead` ×10 不超时；`election_test`/`prevote_test`/`partition_test` 全绿；TSan；quick CI PASS。
- **若 lead 决定不纳入**：必须在 doc17 §6.7 登记"R5 未做，S5d 验收不覆盖 lease/ReadIndex 安全性"，并给 Phase 5 任务；不得默认"顺手在 S5d 里改"（违反纯移动原则）。
- **回滚点**：`R5r_before` = `R5pre_after`；`R5r_after` + patch。
- **依赖**：T09（同文件串行）；必须在 T10 之前完成（保证 S5 搬的是修好的代码）。
- **估时**：0.5–1 天。

### T10 S5a：观测 / 配置 / 租约迁移（约 140 行）【P2，0.5 天】

- **角色**：`s5-migrator-a`
- **输入**：doc12 步骤 5a（方法清单与行号）、§5 验证矩阵 S5a；T14 后源码；doc15 C15-8/C15-10
- **写范围**：`src/include/replication/raft_node.h/cpp`、`src/replication/tcp_transport.cpp`（方法体移动 + Facade 一行转发）、`src/include/replication/tcp_transport.h`（私有声明迁出）
- **动作**：按 doc12 §2 步骤 5a 的清单逐项搬（`PeerMatchIndex/PeerNextIndex/PeerLastAckSeconds`、`SetClusterPorts`、lease setters、`LeaseValid`、`GetRole/LeaderId`、`LastApplied/CurrentTermCommitted`、`LogSize/InMemoryLogSize/CommitIndex/Term`、`LoadHardState`、`WalFsyncCount`），新增 `View()` 一次加锁取齐（供 `Stats`/`HandleSql` 使用）；`ReplicaServer` 保留同名公有方法一行转发。
- **验收**：`election/prevote/multi_node/metrics/partition/tcp_robustness/auth/fault_rpc` 全绿；`HandleSql`/`Stats` 回复字段一致（抽查）；TSan；quick CI PASS。
- **回滚点**：`R5a_before` = `R5r_after`；`R5a_after`。
- **依赖**：T14。**并行**：无（与 T11–T15 串行）。
- **估时**：0.5 天。

### T11 S5b：持久化 / commit / apply / 日志 GC / v1 安装 / 恢复迁移（约 220 行）【P2，1–1.5 天】

- **角色**：`s5-migrator-b`
- **输入**：doc12 步骤 5b、§5 矩阵 S5b；doc13 §4.4 回调契约；doc15 C15-4/C15-5/C15-7；T09 后源码
- **写范围**：`src/include/replication/raft_node.h/cpp`、`src/replication/tcp_transport.cpp`、`src/include/replication/tcp_transport.h`、`src/replication/snapshot_service.cpp`（仅 `SnapshotContext` 的 lambda 改调 `raft_node_` 方法，不改 service 逻辑）
- **动作**：搬 `PersistHardStateLocked`、`CompactWal`、`AdvanceCommitLocked`/`MajorityIndexLocked`/`ResetElectionDeadlineLocked`（S2 纯函数已有，写回 `RaftCore`）、`ApplyCommitted`（三段结构逐字保留 + `apply_mutex_` 归属）、`InstallSnapshot`（v1，`apply_latch_` + 短 `latch_`，禁止合并两套互斥——R13）、`RecoverFromWal` 锁内段 → `RaftNode::RestoreLog`、13 个 `SnapshotContext` lambda 改调 RaftNode 方法。
- **锁/线程红线**：`ApplyCommitted` 的"锁内取区间 → 锁外 ApplyBatch → 锁内推进"逐字保留；`PersistHardStateLocked` 的锁内 fsync 保留（唯一历史例外）；`RestoreLog` 只能在 `Start()` 前调用；禁止 `latch_ → 快照锁` 反向边。
- **验收**：`durability/crash_matrix/log_recovery/snapshot/snapshot_state/compaction/chunked_snapshot/append_batch/linearizability/dst` 全绿；Linux TSan `durability`、`snapshot_state` 0；`snapshot_state_test` 旧格式迁移用例不变；quick CI PASS。
- **回滚点**：`R5b_before` = `R5a_after`；`R5b_after`；v1 install + Recovery 路径单独 patch 便于回滚。
- **依赖**：T10。**并行**：无。
- **估时**：1–1.5 天。

### T12 S5c：follower 入站迁移（约 170 行）【P2，0.5 天】

- **角色**：`s5-migrator-c`
- **输入**：doc12 步骤 5c、§5 矩阵 S5c；T11 后源码
- **写范围**：`src/include/replication/raft_node.h/cpp`、`src/replication/tcp_transport.cpp`（`Vote`、`Apply`→`AppendEntries` 移动 + ServeConnection 分发改调 `raft_node_`）、`tcp_transport.h`
- **红线**：`Vote` 的 PreVote 分支与"落盘失败回滚 `voted_for_`"逐字保留；`Apply` 的"锁外 WAL 组提交"保留；`commit_index_` 推进用 `std::min(leader_commit, log_.LastIndex())`，不得改成 `last_applied_`。
- **验收**：`replication_protocol_test`（9+ 用例）、`durability`、`election`、`prevote`、`partition`、`tcp_robustness`（×20）、`auth`；TSan；quick CI PASS。
- **回滚点**：`R5c_before` = `R5b_after`；`R5c_after`。
- **依赖**：T11。**并行**：无。
- **估时**：0.5 天。

### T13 S5d：leader 循环与客户端路径迁移（约 500 行）【P2，1 天】

- **角色**：`s5-migrator-d`
- **输入**：doc12 步骤 5d、§5 矩阵 S5d；doc15 §4（9 条释放后重取）、§6.2（`ReplicateOnce` 红线）、C15-10；T12 后源码
- **写范围**：`src/include/replication/raft_node.h/cpp`、`src/replication/tcp_transport.cpp`（`RaftLoop`/`StartElection`/`ReplicateOnce`/`Propose`/`Query`/`StartRaft`/`StopRaft` 移动；`raft_node_` 转发）、`tcp_transport.h`
- **红线（逐条对照 doc15 §4.1/§4.2）**：`ReplicateOnce` 的"锁内组包 → 锁外 RPC → 锁外快照发送 → 重取"逐字保留；`SendSnapshotToPeer` 绝不能在 `latch_` 内；`Propose` 等待循环里的 `ReplicateOnce` 调用保留；`Query` 的 lease 四段判断与 `LastApplied` 轮询保留；10ms/1ms/2s/10s/3× 等常量不动；`Stop` 先置真再 join、不改 condition_variable。若 LK15-16（快照发送在 raft 线程、最坏 24s）需要评估，只记录/加 `raft_stop_` 检查，**不在本步改线程模型**。
- **验收**：全量 39 target（Linux `ci.sh --quick`）+ TSan 5 个（`multi_node/election/dst/symmetric_raft/cluster_faults`）+ `symmetric_raft_test` + `multi_node_test` ×10 + `tcp_robustness_test` ×20；`verify_p4.sh`、`verify_p5.sh SOAK_SECONDS=60`；Windows 构建；`grep raft_core_` 只剩 S5e 待清。
- **回滚点**：`R5d_before` = `R5c_after`；`R5d_after`。
- **依赖**：T12。**并行**：无。
- **估时**：1 天。

### T15 S5e：解散 `RaftCore` 【P2，0.25 天】

- **角色**：`s5-migrator-e`
- **输入**：doc12 步骤 5e；T13 后源码
- **写范围**：`src/include/replication/raft_node.h/cpp`、`src/include/replication/tcp_transport.h`、`src/replication/tcp_transport.cpp`
- **动作**：删除 `RaftNode::MutableCore()` 与 `friend class ReplicaServer`；删除 `ReplicaServer::raft_core_` 引用成员；剩余 `raft_core_.` 引用改 `raft_node_->`（编译器驱动）；`RaftNode` 内部 `core_.x → x` 机械替换。
- **验收**：全量 39 target quick CI PASS + TSan；`grep -r "raft_core_" src/ test/` 无输出；`grep "MutableCore" src/` 无输出；Windows 构建。
- **回滚点**：`R5e_before` = `R5d_after`；`R5e_after`。
- **依赖**：T13。**并行**：无。
- **估时**：0.25 天。

### T16 S6：Facade 定型 + 单测 + 全量等价验证 + 文档收口 【P2，2–3 天】

- **角色**：`facade-owner`（S6 期间唯一写 `tcp_transport.*` 的 agent）
- **输入**：doc12 步骤 6、§3（Facade 方案/61 方法归属/转发规则/生命周期）、§5 矩阵 S6；doc13 §5.3 门禁；doc14 §8-B10；doc15 §8；T15 后源码
- **写范围**：`src/include/replication/tcp_transport.h`、`src/replication/tcp_transport.cpp`、`src/include/replication/raft_node.h`（注释订正）、`test/replica/raft_node_test.cpp`（扩展）、`test/replica/replica_facade_test.cpp`（新增）、`scripts/linux/{ci.sh,check_layers.sh}`、`docs/整合/{00_总纲.md,11_Phase1-6检查与剩余问题.md,12_RaftNode拆分方案.md,13_RaftNode风险审查.md,14_Phase4已完模块审核.md,15_Raft锁序与线程契约.md,17_Phase4后续执行计划.md}`
- **子步骤**：
  - **S6-1 Facade 收尾**：删除 `ReplicaServer` 的私有 Raft 方法声明与残留字段；每个旧方法一行转发（§3.2 归属表；`Shutdown/Stats/HandleSql/SetMetrics` 例外）；新增 `auto Raft() -> RaftNode *` 访问器；订正 `raft_node.h:84-86` 的多数派公式注释（doc14 §5.2）。
  - **S6-2 新测试**：`raft_node_test.cpp` 扩展（`InMemoryRaftTransport` 驱动 3 节点：选举、复制、commit、ReadIndex、PreVote、CheckQuorum、全 nullptr 依赖构造）；新增 `replica_facade_test.cpp`（61 个 API smoke；`ReplicaServer probe{0,port}` + `Start/Stop/Shutdown` 幂等；setter 两种顺序；Facade 观测值 == `raft_node_->` 观测值）。
  - **S6-3 脚本**：`ci.sh` TARGETS 补 `log_recovery_test`（若 T02 未补）与 `replica_facade_test`；`check_layers.sh` 核心头清单加 `raft_node.h`、`raft_messages.h`。
  - **S6-4 等价性**：拆分前后各抓一次 `/metrics`（`raft_*` 名称集合 diff 为空）；`propose_latency_seconds` 的 count/sum 量级；`wal_fsync_total` 同写入量不显著变化；`tcp_transport.cpp` 行数目标约 2300 行（doc12 §6-7 的统计口径要注明"类实现量"）；工具实跑（`bustub-replica`、`raftctl`、`replicationd`）。
  - **S6-5 文档收口**：`00_总纲` 索引补 12–18；`11` §4.2/§4.3 改 ✅ 并记录行数/用例数；doc12/13/14/15 的 P1 状态标记按实际回填（含 S3b 偏差、clamp 行为变化、B5 取舍）；本文 §1/§6 回填真实数字与最终证据索引。
- **验收**：全量 `ci.sh`（非 quick）PASS + TSan 0 + ASan/UBSan 0 + coverage ≥79.0%；Windows 全绿（B9 已由 T17 关闭）+ 3 个工具构建；39+1 个 target 全跑；**21 个既有测试文件 + 2 个工具的 SHA256 与 R0b 基线一致**（证明没有"顺手改测试"）；`/metrics` 名称 diff 为空；`lint_docs.sh` PASS；`tcp_transport.h` 不再有 Raft 状态字段；`grep raft_core_` 空。
- **回滚点**：`R6_before` = `R5e_after`；`R6_after` + 按 S6-1..S6-5 分 patch；若 S6 失败可退到 S5e 状态（S5 成果仍在）。
- **依赖**：T15。**并行**：S6-5 的文档编辑可在 S5 后期先行起草（只写 `docs/`），但**最终数字必须等 T16 实测后回填**。
- **估时**：2–3 天。

### T17 Windows B9：`chunked_snapshot_test` 红测修复 【P2 并行轨，0.5 天】

- **角色**：`windows-b9-fixer`
- **输入**：doc14 §8-B9、附录 C（根因复现）；`src/replication/snapshot_store.cpp`（`SaveFromFile` 中 `fopen(state_out,"rb")` + `file::SyncFile`）、`src/replication/file_util.cpp`（`_commit`）；`test/recovery/chunked_snapshot_test.cpp`（5 用例 + 集群用例）
- **写范围**：`src/replication/snapshot_store.cpp`（+ 必要时 `src/include/replication/snapshot_store.h`）、`artifacts/ci/b9/**`
- **动作**：把"对只读句柄 fsync"改为"对写句柄 fsync"——用 `fopen(..., "rb+")`（或保留 `ofstream` 写句柄并在 `close` 前 `flush`+同步）；不改 SnapshotStore 目录/MANIFEST 格式；不改 Linux 路径行为（`fsync` 对只读 fd 合法，但语义等价）。
- **验收**：Windows `chunked_snapshot_test` **5/5 PASS**（集群用例仍 POSIX-only skip）；Linux `chunked_snapshot_test` 6/6；`snapshot_state_test`/`compaction_test`/`crash_matrix_test` 在 Windows/Linux 全绿；`SaveFromFile` 失败路径仍有错误信息（`cannot fsync state.bin` 不再在正常路径出现）。
- **回滚点**：`R-B9_before`（只含 `snapshot_store.*` + `file_util.cpp`）→ `R-B9_after` + patch。
- **依赖**：T03（审计完成后再动代码即可）。**并行**：与 T07/T08/T09/T10 等**文件不相交**，可全程并行；但 **Windows `build/` 是共享资源**，与其它需要 Windows 构建的任务错峰执行（或约定 `build/` 的使用窗口）。
- **估时**：0.5 天。

### T18 final auditor F（交付前终审）+ 交付判定 【P3，0.5 天】

- **角色**：`final-auditor`（与 T03 同一角色的第二道 gate；必须用"新鲜上下文"复核，不能复用实现者的自述）
- **输入**：T16 的全部证据（最终 CI 日志、metrics 抓取、行数/字段统计、测试 SHA 对比）、doc12/13/14/15/16、本文件、`artifacts/rollback/R6_*/MANIFEST.md`
- **写范围**：`docs/整合/19_Phase4终审复验.md`（新）；只读源码
- **动作**：按 §6 的最终交付标准逐项复验（代码结构/测试/CI/兼容性/文档/回滚），复核 T03 的遗留问题是否闭环；对 S4/S5 的"纯移动"做抽样 diff 审查（R0b vs R6 的补丁链）；给出 **PASS / CONDITIONAL / FAIL** 与"是否可宣称 Phase 4 RaftNode 拆分完成"。
- **验收**：每条结论有命令/证据；PASS 的前提是 §6 的所有"必须"项满足、"豁免"项均有书面理由；否则给 CONDITIONAL/FAIL + 阻塞项清单。
- **回滚点**：doc only（删文档）。
- **依赖**：T16 + T17。**并行**：无（最后一步）。
- **估时**：0.5 天。

---

## 4. 并行 / 串行判定

### 4.1 串行主链（必须按顺序，后一个依赖前一个的文件状态/锁语义）

```text
[T01 基线] ∥ [T02 全量 CI]
        └──────────┬──────────┘
                   ▼
              [T03 final auditor A]  ← P0 门禁：GO/NO-GO
                   ▼
              [T04 R-SNAP-02/03/04 + B4]
                   ▼
              [T05 B6 生命周期 + C15 契约]
                   ▼
              [T06 B2 消息头]
                   ▼
              [T07 S4a]
                   ▼
              [T08 S4b]
                   ▼
              [T09 S5 前置正确性]
                   ▼
              [T14 R5 lease/ReadIndex]（建议纳入）
                   ▼
              [T10 S5a] → [T11 S5b] → [T12 S5c] → [T13 S5d] → [T15 S5e]
                   ▼
              [T16 S6]
                   ▼
              [T18 final auditor F] → 交付
```

> 主链上的每一个箭头都意味着"同一文件族的下一次写入"，**不能用"写范围不相交"来并行**；
> 因为 S4/S5 的核心风险是"同一把锁的临界区被两个 diff 交叉修改后无法二分定位"（doc12 §4-R1/R2）。

### 4.2 可并行轨道（仅两条）

| 轨道 | 任务 | 为什么安全 | 冲突面 | 协调规则 |
|---|---|---|---|---|
| A | T01 基线 ∥ T02 全量 CI | T01 只写 `artifacts/rollback/`；T02 只写构建目录 + `ci.sh` 一行 + `artifacts/ci/` | `scripts/linux/ci.sh`（T02 改、T01 记录） | T02 改完 `ci.sh` 后通知 T01 在 MANIFEST 中登记该文件的新哈希 |
| B | T17 Windows B9 ∥ 主链（T07/T08/T09/T10 等） | T17 只写 `snapshot_store.*`；主链只写 `tcp_transport.*`/`raft_node.*`/`snapshot_service.*`/测试 | 无文件交集；**Windows `build/` 共享** | 约定 T17 用独立构建目录 `build-b9/`（或与主链错峰使用 `build/`）；T17 的 Linux 复验用 `build-linux` 单跑 `chunked_snapshot_test`，不改其它文件 |
| C（弱） | T16-5 文档起草 ∥ S5 后期 | 只写 `docs/`，不碰源码 | 无 | 文档中的"实际数字"必须在 S6 实测后回填，起草阶段只写结构与占位 |

### 4.3 禁止并行清单（必须串行）

1. **T04/T05/T06/T07/T08/T09/T14/T10–T15/T16 之间任意两者**：共用 `tcp_transport.h/.cpp`（+ 后段 `raft_node.h/.cpp`、`snapshot_service.*`），且都属于"锁语义逐步迁移"的同一条链。
2. **T02 与任何源码改动**：CI 基线必须在"未审计代码"上先跑完；基线跑完后才能进 T04。
3. **T03 与任何源码改动**：auditor 要求"审核前后源码 SHA 不变"，期间不能有人改源码。
4. **两个任务同时使用同一构建目录**（Windows `build/`、WSL `build-linux/`、`build-tsan/`）：会互相覆盖 `.ninja_log`/目标产物，导致"绿的是旧二进制"（doc12 R11 的教训）。
5. **任何任务与 T18 并行**：T18 要求最终状态冻结。

### 4.4 文件族所有权（advisory，但建议 lead 当硬约束用）

| 文件 / 目录 | 唯一 owner（同一时刻） | 说明 |
|---|---|---|
| `src/replication/tcp_transport.cpp` | T04→T05→T06→T07→T08→T09→T14→T10→…→T16（按序） | 主战场，任何时刻只允许一个 agent 写 |
| `src/include/replication/tcp_transport.h` | 同上 | 同上 |
| `src/replication/snapshot_service.cpp` + `.h` | T04 → T09 → T11（T16 只读） | T11 只许改 `SnapshotContext` 调用点，不许改 service 逻辑 |
| `src/replication/raft_node.cpp` + `.h` | T07（RaftCore 定义）→ T08 → T10–T15 → T16 | T15 后 `raft_core_` 清零 |
| `src/replication/snapshot_store.cpp` + `file_util.cpp` | **T17 独占** | 主链不得碰 |
| `test/recovery/*.cpp` / `test/replica/*.cpp` | 按任务卡分配；同一文件同一时刻只允许一个 owner | 新增用例优先放 task 自己的文件，避免冲突 |
| `scripts/linux/{ci.sh,check_layers.sh}` | T02（ci.sh TARGETS）→ T16（最终补全） | 其它任务不得改 |
| `docs/整合/00,11,12,13,14,15,17` | T16 独占（T18 只读） | 其它任务只读 |
| `docs/整合/18_Phase4终审.md` | T03 独占 | — |
| `docs/整合/19_Phase4终审复验.md` | T18 独占 | — |
| `artifacts/rollback/**` | `baseline-keeper`（T01 及每个任务的"建基线"动作由执行该任务的 agent 完成，但目录命名/格式统一） | 每任务结束后不得再由别人改 |
| `artifacts/ci/**` | 各任务写自己的子目录 | 不得覆盖别人的证据 |

---

## 5. 检查点与门禁（Gate 时序）

| Gate | 何时 | 谁执行 | 必须跑的检查 | 通过判据 | 产出/证据 |
|---|---|---|---|---|---|
| **G0** | T01+T02 完成、T03 开始前 | `ci-runner` | 全量 `ci.sh`（非 quick）+ TSan + ASan/UBSan + coverage + Windows 全构建 + flake 基线 | `RESULT: PASS`；TSan 0；ASan/UBSan 0；coverage ≥79.0%；Windows 仅 B9/POSIX-skip 例外 | `artifacts/ci/20261127_baseline/` |
| **G1** | T03 完成 | `final-auditor` | 8 问审计 + 源码 SHA 前后一致 | 明确 GO/条件性 GO/NO-GO；遗留 P0 为空 | `docs/整合/18_Phase4终审.md` |
| **G2** | T04+T05+T06 完成 | 主链 agent 自测 + `ci-runner` 复核 | `ci.sh --quick` + TSan（snapshot/lifecycle/metrics 组）+ Windows 构建 | quick PASS；TSan 0；新测试私房红→绿记录齐全 | `R1/R2/R3_*` 基线 + `artifacts/ci/fix-*/` |
| **G3** | T07 完成 | `s4-migrator` + `ci-runner` | 全 target 构建（Win+Linux）+ quick CI + TSan 12 target + 人工 diff 审查 | 全绿；diff 只有 `raft_core_.` 前缀 + 声明移动 | `R4a_*` + diff 审查记录 |
| **G4** | T08 完成 | `s4-migrator` + `ci-runner` | quick CI + TSan + T-LK-06 + `symmetric_raft_test` + `multi_node`×10 + `verify_p4/p5` | 全绿；`grep` 单一 mutex；ASan 无 UAF | `R4b_*` |
| **G5** | T09+T14 完成、T10 开始前 | `s5-prereq-fixer`/`readindex-fixer` | T-03/T-04/T-05/T-15/T-09/T-10 + quick CI + TSan | 全绿（记录先红） | `R5pre_*`、`R5r_*` |
| **G6** | **每个** S5 批次完成后（T10/T11/T12/T13/T15 各一次） | `s5-migrator-*` + `ci-runner` | 该批 target 集合（doc12 §5 矩阵）+ TSan 指定组 + quick CI | 全绿；TSan 0；无挂起（`timeout` 包裹） | `R5a..R5e_*` |
| **G7** | T13 完成（S5d，最大一批） | `ci-runner` | 全量 39 target + TSan 5 target + `symmetric_raft_test` + `multi_node`×10 + `tcp_robustness`×20 + `verify_p4/p5` | 全绿；时序敏感用例 10 次不超时 | `R5d_*` + 压测日志 |
| **G8** | T16 完成 | `facade-owner` + `ci-runner` | 全量 `ci.sh` + Windows 全绿（B9 已闭）+ 等价性（metrics diff/行数/工具实跑）+ `lint_docs` | 全部满足 §6 的"必须"项 | `R6_*` + 最终 CI 证据 |
| **G9** | T17 完成（可在 G4–G6 间任意时点） | `windows-b9-fixer` | Windows `chunked_snapshot_test` 5/5 + Linux 6/6 + 相关快照 target | 全绿 | `R-B9_*` |
| **G10** | T18 | `final-auditor` | 复验 §6 全部项 + 抽样 diff | PASS/CONDITIONAL/FAIL 明确 | `docs/整合/19_Phase4终审复验.md` |

> 每个 gate 的 TSan 必须按 doc15 §8.2 的方式跑（`halt_on_error=0` + `timeout` 包裹 + `grep "WARNING: ThreadSanitizer"`），
> 且把 `lock-order-inversion` 与 `data race` 都当失败；Windows 不能替代 TSan。

---

## 6. 最终交付标准（DoD）

> 只有下列 **6.1–6.6 全部满足**、且 **6.7 的豁免项有书面理由**、并由 T18 签字，才可以对外宣称
> "Phase 4 的 RaftNode 拆分完成"。任一"必须"项不满足 → 只能宣称"部分完成"并列出未完成项。

### 6.1 代码结构（可机检）

| 检查 | 命令/判据 | 目标 |
|---|---|---|
| `ReplicaServer` 不再持有 Raft 状态 | `grep -n "RaftState raft_state_\|std::mutex latch_;\|log_;\|commit_index_" src/include/replication/tcp_transport.h` | 0 命中（Raft 状态全部在 `RaftNode` 内） |
| `RaftNode` 是唯一状态宿主 | `grep -rn "RaftState" src/include/replication/*.h` | 只有 `raft_state.h`（类定义）与 `raft_node.h`（成员）命中 |
| 引用别名已解散 | `grep -rn "raft_core_\|MutableCore" src/ test/` | 0 命中 |
| 头文件依赖合规 | `bash scripts/linux/check_layers.sh`；`grep "tcp_transport.h" src/include/replication/raft_node.h` | PASS；0 命中 |
| 行数/字段目标 | `wc -l src/replication/tcp_transport.cpp`；`ReplicaServer` 私有字段数 | `tcp_transport.cpp` ≈2300 行（doc12 §6-7 口径，±20%）；Raft 字段 0 |
| 公共 API 兼容 | 21 个既有测试文件 + 2 个工具对 `ReplicaServer` 的用法 | 全部编译通过、SHA 与 R0b 基线一致 |

### 6.2 测试与 CI（量化门槛）

| 项 | 判据 | 证据 |
|---|---|---|
| 全量 CI（Linux） | `bash scripts/linux/ci.sh`（非 quick）`RESULT: PASS` | `artifacts/ci/final/` |
| target 覆盖 | 39 个测试文件全部在 `ci.sh` 的 `TARGETS`（+ `replica_facade_test` = 40） | `ci.sh` + 各 target 日志 |
| TSan | 0 条 `WARNING: ThreadSanitizer`（含 lock-order-inversion）；12+ target；每批 S4/S5 都跑过 | `artifacts/ci/*/tsan/` |
| ASan/UBSan/Valgrind | 0 报错；Valgrind 至少 `replication_protocol_test` 通过 | CI 输出 |
| coverage | `src/replication/*` 行覆盖率 ≥ **79.0%**，不低于 doc11 §8 基线（3982/5039 行、332/358 函数） | CI 输出 |
| Windows | 39/40 target 构建通过；可运行用例全绿（POSIX-only skip 登记；B9 已闭） | `artifacts/ci/final/windows.md` |
| 定向测试 | T-LK-01..06、T-03、T-04、T-05、T-07、T-08、T-11、T-12、T-14、T-15 全部存在且绿（或按 §6.7 豁免） | 测试清单与运行日志 |
| 时序稳定性 | `multi_node_test` ×10、`tcp_robustness_test` ×20、`symmetric_raft_test` ×3 无失败/超时 | 压测日志 |
| 多进程 | `verify_p4.sh`、`verify_p5.sh SOAK_SECONDS=60`、`verify_backup.sh` PASS | 脚本日志 |

### 6.3 等价性与兼容性

| 项 | 判据 |
|---|---|
| wire 编码 | `Encode*/Decode*` 与 R0b 逐字节 diff 为空（只允许 include/类型位置变化） |
| 磁盘格式 | WAL `magic/version`、`SnapshotStore` MANIFEST version、SQL `SQLS v2`/命令版本全部不变；`snapshot_state_test` 的旧格式迁移用例全绿 |
| 指标面 | 拆分前后 `/metrics` 的 `raft_*` 名称集合 diff 为空；`wal_fsync_total` 在同写入量下同量级 |
| 工具 | `bustub-replica`、`bustub-sql-client`、`raftctl`、`replicationd` 构建 + 基本实跑（`--help` 或 demo）通过 |
| 测试文件完整性 | 21 个既有测试文件 SHA256 与 R0b 基线一致（只允许新增文件/新增用例的场景：`raft_node_test` 可扩、`raft_p0_regression_test` 可扩，但必须记录理由） |

### 6.4 文档

| 项 | 判据 |
|---|---|
| 终审报告 18（T03） | 存在；8 问齐全；GO/NO-GO 明确；证据充分 |
| 终审复验报告 19（T18） | 存在；按 §6 逐项复验；PASS/CONDITIONAL/FAIL 明确 |
| doc16（修改文件清单） | 存在且与 R0/当前工作区对账一致；T01/T03 引用其 §1.3/§9 |
| 本文 doc17 | §1 矩阵状态全部更新（✅/🧊）；§6 的"实际数字"回填；任务卡与实际 commit 对应 |
| 12/13/14/15/16 状态回填 | doc12 步骤完成标记；doc13 风险表状态；doc14 B 表；doc15 §9.3 待办（索引、T-LK 落地、B5 记录）；doc16 与最终代码对账一致 |
| `00_总纲` | 索引补 12–19 |
| `11` | §4.2/§4.3 改 ✅（SnapshotService/RaftNode 已抽出），记录行数/用例数 |
| `lint_docs` | `bash scripts/linux/lint_docs.sh` PASS（链接/围栏/符号引用） |

### 6.5 回滚与可追溯

| 项 | 判据 |
|---|---|
| 基线 | `R0b`（T01）→ `R1`（T04）→ `R2`（T05）→ `R3`（T06）→ `R4a`（T07）→ `R4b`（T08）→ `R5pre`（T09）→ `R5r`（T14）→ `R5a..R5e`（S5）→ `R6`（S6）→ `R-B9`（T17）；每个都有 MANIFEST + SHA256 |
| 补丁 | `artifacts/rollback/patches/R*.patch` 覆盖每个任务；patch 可 `patch -p1 -R` 反向应用 |
| 恢复演练 | 至少 3 个随机基线的"恢复 dry-run"（拷到临时目录 + `sha256sum -c` + 与当前 diff）通过 |
| 不可回滚点 | 本计划**不涉及** wire/磁盘格式变化，因此全部可回滚；如果某任务发现必须改格式，**停止并上报 lead**（不得自行决定） |

### 6.6 验收记录模板（每个 gate 必须填）

```text
Gate: <G0..G10>        任务: <Txx>        日期: <YYYY-MM-DD>
执行人/角色: <agent-name>     平台: <Windows | WSL Ubuntu>
命令: <粘贴实际命令>
结果: PASS / FAIL / BLOCKED       关键数字: <用例数 / TSan 警告数 / coverage>
失败项: <none | 列表>
证据路径: <artifacts/ci/... | R*_*/MANIFEST.md>
备注: <已知 flake / 平台 skip / 需要 lead 决策>
```

### 6.7 已知限制与豁免（必须写进终审报告 18/19，不能默认"全绿"）

| 项 | 处理方式 |
|---|---|
| Windows 无 TSan；`multi_node_test`/`prevote_test` 等 POSIX-only | 锁正确性只认 Linux TSan；Windows 只保证编译/功能/无新增红 |
| R-INV-10（commit 靠轮询延迟） | 行为/时序变化，**Phase 5 单独任务**；本计划不修（不得在 S5 纯移动里顺手改） |
| R-INV-12/13/17（P3 记录项） | 随 T14 顺带注释/简化；不单独验收 |
| R-SNAP-05（staging 键）/R-SNAP-09（term 二次取） | 若 T04 未做，登记"未修 + Phase 5/6 任务"；不得在 S5b 迁移中顺手改（避免行为变化混入） |
| R-TH-04/05/06/08（WalWriter/停机/指标注销） | 不在本次范围；由 T05 的 Shutdown/生命周期语义缓解一部分，其余登记 Phase 5（`ReplicaApp`/`ReplicaConfig` 收口） |
| R13（两套快照安装互斥） | Phase 6 决策；S4/S5 **禁止合并** |
| B5（`log_append_latch_` 覆盖 fsync） | 接受方案 A；S4/S5 不得为吞吐撤锁；若要改走 doc13 §3.2 方案 B（独立任务 + 磁盘格式版本号） |
| 无 git | 回滚靠文件快照 + patch；审计靠 MANIFEST + SHA256；不得声称"可 git bisect" |
| R-SNAP-01/R-INV-08 的 00:47 修复 | 若 T03 审计发现实现有误，按 T03 的 NO-GO/新增任务处理，**不得带着未审计的修复进 S4** |

### 6.8 停止条件（出现即停，上报 lead 决策）

1. T02 全量 CI 存在**无法归因**的失败（既不是已知 B9，也不是测试自身 flake），且影响 ≥3 个 target。
2. T03 的审计结论为 **NO-GO**，或发现 00:47 改动引入新的 P0（如死锁/UAF/提交点回退）。
3. S4/S5 任一批次出现 **TSan 报告**且无法用"与基线相同的已知问题"解释。
4. 某任务发现必须改 wire/磁盘格式、必须改现有测试语义、必须改 `CMakeLists.txt`——即超出本计划硬约束。
5. S5d 之后 `symmetric_raft_test`/`verify_p4` 出现可复现失败（说明"纯移动"破坏了时序/线程契约）。
6. 总耗时超过计划 1.5 倍（约 27 人日）仍未到 S6——重新评估是否把 S5b/S5c 拆更细或调整范围（不得压缩验收）。

---

## 7. 待拍板决策（D1–D10，默认建议）

| ID | 决策点 | 关联任务 | 默认建议 | 若不拍板的后果 |
|---|---|---|---|---|
| D1 | `AdvanceCommitIndex` 的 clamp 语义是否保持（已是接线后的生产行为） | T07/T16 | **保持现状**（doc14 §5.3 的防御性修复），在 doc12/13 回填"行为变化"记录；不改成 assert（会引入新崩溃面） | S4 迁移时误把它当"纯重构"而回退，重新引入 R-INV-07 越界 |
| D2 | P0-2 性能取舍 | T07/T13 | **方案 A（接受串行化）**，doc15 已记录；`raft_node.h` 注释写明"不得撤锁" | 迁移 Propose 时被"优化"回并发写 WAL，重开 R-INV-05 |
| D3 | 两套快照安装互斥（R13）是否在 S4/S5 合并 | T11 | **不合并**，留 Phase 6 | 改变 follower 并发安装可见状态，无法用测试定位 |
| D4 | v1 `InstallSnapshot` 无 term 的协议缺口 | T11/T16 | **本阶段只记录**（legacy 路径），不改 wire | 误加 term 字段 = 改 wire 格式，破坏兼容 |
| D5 | R-SNAP-10 的实现方式 | T09 | **方案 a**：`SnapshotContext` 增加 `apply_guard` 回调（`take_latch_ → apply_mutex_ → latch_`，禁止反向） | 若选错方向会出现 `latch_ → take_latch_` 反向边 = 死锁 |
| D6 | 回滚机制是否改用 git | T01 及所有 | **不用 git**（沿用现有文件快照 + patch；R0 已按"不 git init"建立，保持一致性） | git init 会改变工作区语义、且与既有 artifacts 约定冲突 |
| D7 | R5（lease/ReadIndex）是否纳入本计划 | T14 | **纳入**（doc14 §7.1 把 R5 列为 S5 进入条件；成本 0.5–1 天） | 若不做，S5d 验收不得覆盖 ReadIndex/lease 安全；需在 doc17 §6.7 登记豁免 |
| D8 | R-SNAP-05/06/09 是否在 T04 一并做 | T04 | **做 06（注释，零风险）；05/09 记录 + Phase 5/6**（避免行为变化混入） | 若强行全做，T04 时长 +0.5 天且引入 term/staging 行为变化 |
| D9 | setter 冻结策略（`chunked_snapshot_test.cpp:405` 的 Start 后 SetTransport） | T05 | **保留兼容 + warning，不做 assert-only**（doc14 B6 明令）；S4b 构造注入后 S6 再收紧 | assert-only 会让既有测试直接失败，属于改测试语义 |
| D10 | T18 是否必需 | T16/T18 | **必需**（独立复验；与 T03 同一角色的第二 gate），除非 lead 明确把 T18 合并进 T16 并由另一个 agent 复核 | 实现者自证"完成"，与 doc14 的独立审计精神冲突 |

---

## 8. 计划自身风险登记（R-Plan-01..08）

| ID | 风险 | 影响 | 缓解 |
|---|---|---|---|
| R-Plan-01 | 多个 subagent 同时写 `tcp_transport.*`（"写范围不相交"是 advisory，不是锁） | 交叉修改无法二分定位，回滚粒度失效 | §4.4 文件族 owner + task `blocked_by` 链 + 每任务开始前 `sha256sum` 校验上一任务基线 |
| R-Plan-02 | WSL 全量 CI 耗时长/资源不足（ASan/TSan/UBSan/Valgrind/coverage 各自构建一遍） | T02/T11–T13 卡住 | `timeout` + 后台 job + 只重跑失败阶段；先 `--quick` 再全量；构建目录复用 |
| R-Plan-03 | Windows 构建与 WSL 构建"绿的是旧二进制"（doc12 R11） | 假绿 | 每次跑测试前核对 `.ninja_log`/二进制 mtime 晚于源码 mtime；CI 日志记录 target 路径与时间 |
| R-Plan-04 | 无 git/R0 过期 → 无法逐行证明"纯移动" | 审计成本高 | 每任务保留 `diff -u` patch；T03/T18 抽样审查；关键文件用 SHA256 链 |
| R-Plan-05 | 测试 flake（`LeaderNoopCommitsBeforeRead` 历史偶发） | 误判回归/掩盖新问题 | T02 先建 flake 基线（×20）；S4/S5 用"与基线相同的失败率"判定，不把已有 flake 当新增 |
| R-Plan-06 | TSan 在 WSL 上可能因资源/内核限制报 noisy/挂起 | 验收延误 | 按 doc15 §8.2 的 12 target 最小集；每个 target 外套 `timeout 300`；`halt_on_error=0` |
| R-Plan-07 | R-SNAP-04 的"先 restore 后 publish"与 `SnapshotStore` 两阶段语义冲突，可能被迫改 store 格式 | 违反硬约束 | T04 先只做"restore 失败删除已 publish 世代 + 回滚内存 base"的最小方案；不得改 MANIFEST 格式；若必须改 → 停止上报（§6.8） |
| R-Plan-08 | 时间估计偏乐观（doc12 的 S4/S5/S6 是 9–13 天，本计划加了修复/审计/CI，实际可能 15–20 天） | 交付延期 | 每个 gate 结束后更新剩余估计；允许把 S5b/S5c 拆更细，但不得压缩验收 |

---

## 9. 附录

### 9.1 基线/回滚点命名与格式（每个任务必须遵守）

```text
artifacts/rollback/
├── R0_20261127/                  # 历史基线（已过期，仅作审计参照）
├── R0b_20261127/                 # T01：当前 00:48 状态（11→80+ 文件）
│   ├── MANIFEST.md               # 时间/文件数/SHA256/guard 哈希/恢复命令/与 R0 差异
│   └── files/<原相对路径>         # 只读副本
├── R1_20261127/  (T04 之后)       # 命名建议：R<step>_<date> 或 R<step>_<date>_after
├── ...
└── patches/
    ├── R1-C1-R-SNAP-02.patch
    ├── R1-C2-R-SNAP-03.patch
    └── ...
```

- 每个任务**开始前**：复制"本次写范围"的文件 + 记录 guard 哈希（写范围之外、但必须保持不变的文件）；
- 每个任务**结束后**：生成 `R<n>_after` + `diff -u R<n>_before R<n>_after > patches/R<n>.patch`；
- 回滚命令：`cp -a artifacts/rollback/R<n>_before/files/. .` + `sha256sum -c <清单>`；
- 任何任务不得修改已有的 `artifacts/rollback/R0*` 目录（只读历史）。

### 9.2 证据复现命令（只读，不改代码）

```powershell
# 1) 当前行数/哈希
(Get-Content .\src\replication\tcp_transport.cpp).Count
Get-FileHash .\src\replication\tcp_transport.cpp -Algorithm SHA256
# 2) 锁/状态密度
(Select-String -Path .\src\replication\tcp_transport.cpp -Pattern '\blatch_\b' -AllMatches).Matches.Count
(Select-String -Path .\src\replication\tcp_transport.cpp -Pattern 'std::scoped_lock' -AllMatches).Matches.Count
(Select-String -Path .\src\replication\tcp_transport.cpp -Pattern 'raft_state_' -AllMatches).Matches.Count
# 3) 旧字段/死字段应无输出
Select-String -Path .\src\replication\tcp_transport.cpp, .\src\include\replication\tcp_transport.h -Pattern '\b(current_term_|voted_for_|leader_id_|role_)\b'
Select-String -Path .\src\include\replication\tcp_transport.h -Pattern 'snapshot_index_|snapshot_stage_|snapshot_send_latch_'
# 4) 测试/CI 对齐
(Get-ChildItem .\test\recovery, .\test\replica -Filter *test.cpp).Count
Select-String -Path .\scripts\linux\ci.sh -Pattern '^TARGETS='
# 5) 回滚基线
Get-Content .\artifacts\rollback\R0_20261127\MANIFEST.md
```

```bash
# WSL/Linux（在 /home/administrator/bustub）
git status 2>&1 | head -2                     # 应为 not a git repository
sha256sum src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp
wc -l src/replication/tcp_transport.cpp src/replication/raft_node.cpp
ls build-linux/test/raft_node_test build-linux/test/raft_p0_regression_test  # 存在即说明已构建过新 target
```

### 9.3 任务 → 用户清单映射

| 用户清单项 | 本计划任务 | 备注 |
|---|---|---|
| 全量 CI | T02 | P0；Windows + WSL 全量 + TSan + flake 基线 |
| final auditor | T03（Gate-A）、T18（Gate-F） | T03 必做（00:47 改动未审计）；T18 为交付前终审 |
| R-SNAP-02/03/04 | T04 | 同任务包含 B4 回调签名/`reply.term`、R-SNAP-06/08 |
| S4a / S4b | T07 / T08 | S4b 依赖 T05（B6）与 T07 |
| S5 分批 | T10/T11/T12/T13/T15（+前置 T09、T14） | 严格串行；S5b 前必须 T09；S5d 前建议 T14 |
| S6 Facade | T16 | 含新测试、等价验证、文档收口 |
| Windows B9 | T17 | 并行轨；S6 的 Windows 全绿验收前闭环 |
| （清单外，但 doc14 §8 强制） | T01 基线、T05 B6、T06 B2 | 缺任一项 S4 应 NO-GO |

### 9.4 任务 → 风险 ID 覆盖索引（供 auditor 抽查）

| 任务 | 主要覆盖的风险/不变量 |
|---|---|
| T02 | 全量基线、flake、TSan 覆盖（R11 平台约束） |
| T03 | 对 R-INV-01/02/03/04/07/16、R-LK-01/02/03/06、R-SNAP-01/07、R-TH-01/02/03 逐条复核 |
| T04 | R-SNAP-02/03/04/06/07/08；B4（`on_higher_term`/`adopt_leader`） |
| T05 | R-TH-01/02/03/07、R-LK-05/01、C15-2/3/4/6/8；T-LK-01/06 |
| T06 | doc12 R4（头文件循环依赖）、B2-②③ |
| T07 | doc12 R1/R2/R5、C15-1/2/3/4、B5 记录 |
| T08 | doc12 R3/R5/R6/R8、C15-1/6/8、R-TH-01/02/07 的收口 |
| T09 | R-SNAP-07/10、R-INV-06/08/09、R-LK-07 |
| T14 | R-INV-11/12/13/14/15（R5） |
| T10–T13/T15 | doc12 §4 的 12 条迁移风险（R1–R13）、C15 十条契约、doc15 §4 的 9 条重取结构 |
| T16 | 等价性/指标面/API 兼容、B10 文档 |
| T17 | B9（Windows 已知红） |

---

*本文是执行计划，不是完成度声明。基线：2026-11-27 00:48 工作区；本文编写过程未修改任何源码、CMake 或构建目录；
只新增本文件。若代码在本文之后发生变化，以代码为准，并由 T03/T18 在审计报告中列出差异。*
