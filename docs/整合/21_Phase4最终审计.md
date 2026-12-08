# 21 Phase 4 最终审计（S4/S5/S6 最终树 · 独立只读复核）

> **文档编号**：21（T18/T20 final auditor F 的独立复验报告）
> **审计时间**：2026-11-27 20:14–20:48（Asia/Shanghai），审计快照时刻约 20:45
> **审计角色**：`t20-final-audit`（独立于 S4a–S6 全部实现者）
> **审计对象**：Phase 4 RaftNode 拆分的最终树（S4a/S4b → S5a–S5e → S6），
> 以及 `artifacts/ci/t07…t16`、`artifacts/rollback/`、`artifacts/ci/t17_tsan_flake`、
> `artifacts/ci/t18_windows_post_s6` 中的证据
> **写入范围**：仅本文件（`docs/整合/21_Phase4最终审计.md`）；**未修改任何源码 / 测试 / CMake / build /**
> （审计期间源码与 build 的变化全部来自并行任务 `t17-flake-fix`、`t18-windows-post-s6`、`t19-docs`，
> 见 §0.2）
> **上游文档**：[17_Phase4后续执行计划](17_Phase4后续执行计划.md)（DoD 与任务卡）、
> [18_Phase4终审](18_Phase4终审.md)（T03/Gate-A）、[19_S4入口终审](19_S4入口终审.md)（S4 入口）、
> [20_Phase4完成报告](20_Phase4完成报告.md)（实现者侧交付报告，本审计对其数字做独立复算）

---

## 0. 结论摘要（先看 12 条）

1. **审计快照是最终树**：4 个核心文件 SHA256 与本审计开始时一致，且与
   `artifacts/ci/t16_s6/after.sha256`（R6_after）逐字节相同 → **最终树 = S6 验收树**，不是"绿在旧二进制"。
2. **S4a–S6 的"结构目标"全部达成**：S4a 聚合、S4b 所有权迁移、S5a–S5e 方法体迁移、S6 解散过渡结构；
   全仓 `RaftCore` / `core_` / `raft_core_` / `MutableCore` / `friend class ReplicaServer` = **0**。
3. **单状态 / 单锁成立**：`RaftState` 唯一真相在 `RaftNode::raft_state_`；RaftNode 独占 40 个
   Raft 状态/锁/指标字段；保护 Raft 状态的锁只有 `latch_` 一把（66 处 RaftNode 内获取 + 7 处
   Facade 经 `Latch()` 借用），`apply_latch_/apply_mutex_/log_append_latch_` 分工与偏序未变。
4. **61 个兼容公有 API 成立**：`ReplicaServer` 公有段 65 条声明 = 4 条特殊成员（ctor/dtor/deleted copy）
   + **61 个兼容 API**；S6 前后公有段（去注释）逐字不变，独立复跑 `verify_s6.py` **27/27 PASS**。
5. **职责边界达成**：`ReplicaServer` 已无 Raft 状态字段；私有 Raft 算法方法体 = 0；仅剩 1 个网络分发
   转发 `Apply`、2 个无调用者的快照包装（死代码）与 1 个仍留在 Facade 的 v2 分块安装编排
   `InstallSnapshotChunk`（`SnapshotService` 未迁移，按计划属 S6 后/Phase 5 范围）。
6. **S4a 无独立证据目录（`artifacts/ci/t07` 不存在）**：只能由 `R3_after + T05T 补丁 → t08/before`
   重建；本审计重建后证明 S4a 是纯机械改动（`tcp_transport.cpp` 417 行全部是 `raft_core_.` 前缀替换，
   无控制流/常量变化；`tcp_transport.h` +166/−135 为结构体搬移与注释）。**T07 的运行时验收证据缺失**。
7. **S4b–S6 的哈希链完整**：t08_after = t10_before、t10_after = t11_before、t11_after = t12_before、
   t12_after = t13_before、t13_after = t14_before、t14_after = t16_before、t16_after = 当前核心树，
   逐段 SHA256 全部对上（见 §3.2）。**但 t12_s5c/before/ 目录不存在**（只有 before.sha256），
   R5c_before 的回滚材料缺失。
8. **wire / disk / CMake 未变（硬约束满足）**：39 个 `Encode*/Decode*`、`FillAppendEntries` 与
   S4a 树逐 token 相同；`kMagic=0x314C5242`、`kProtocolVersion=3` 未变；`raft_messages.h`、
   `wal_record.h`、`snapshot_store.*`、`snapshot_service.*`、`wal_writer.*`、`src/replication/CMakeLists.txt`、
   `scripts/linux/{ci,check_layers,lint_docs}.sh` 与 R3_after 基线**逐字节一致**；`CMakeLists.txt`、
   `test/CMakeLists.txt` mtime/SHA 未变（未 reconfigure）。
9. **Linux 全量 CI 证据基本充分**：run4 **14/14 PASS（308s）**；base/ASan/TSan/UBSan 四构建 × 38 target
   × 213 用例 = **852 次执行、0 失败**；TSan/ASan/UBSan/Valgrind 0 报告；coverage 独立复算
   **79.93%（4264/5335 行）**，达到 79.0% 门槛；`raft_node.cpp` 83.6% 行 / 87.3% 函数，
   `tcp_transport.cpp` 76.2% 行 / 89.9% 函数。
10. **测试证据仍不满足 doc17 §6.2 的 DoD**：`ci.sh TARGETS` 仍为 38，缺 `log_recovery_test`、
    `s4_lifecycle_regression_test`；**没有 `replica_facade_test`**；T-LK-02/03/04/05、T-03/T-04/T-05/T-15、
    T-09/T-10 定向测试不存在；S6-1 `Raft()`` 访问器、S6-2 新测试、S6-3 脚本更新、S6-4 metrics/工具实跑
    均未落地（或在计划外被跳过）。**按 DoD 逐条判：未满足。**
11. **T09 / T14(R5) 未执行，已知 P1/P2 正确性缺口仍在最终树**：R-SNAP-10（`TakeSnapshot` 不与
    `apply_mutex_` 串行）、R-INV-06（no-op/Propose WAL 失败不回滚 `log_`，行 1015-1023、1185-1192）、
    R-INV-09（`MajorityIndexLocked` self 进度用 `log_.LastIndex()`，行 500）、R5（ReadIndex ack 未校验
    `reply.term==term`、lease setter 无参数校验且 `max_clock_drift_ms_` 无读取点）。这些是**迁移前既有缺陷**，
    S4–S6 未引入但原样搬入 RaftNode；doc20 §6 已登记为开放风险并给出 Phase 5 方向，但 **doc17 §6.7 要求的
    正式豁免条目与 Phase 5 任务 ID 仍不完整**（T09/T14 在 doc17 里仍是"必做"状态）。
12. **最终判定（双轴）**：
    - **Gate-F / S4/S5/S6 结构迁移：GO（PASS）**——可宣称"Phase 4 RaftNode 拆分完成"。
    - **doc17 §6 全量 DoD / "Phase 4 全部完成"：NO-GO（条件性，未满足）**——T09/T14、测试门禁、
      S6 收尾项、回滚/证据链与 Windows 最终签字仍有缺口；修完 §8.2 的 must-fix 后可转无条件 GO。
    - **不建议**对外宣称"所有已知风险清零 / 生产级"。

### 0.1 判定速览

| 维度 | 判定 | 依据 |
|---|---|---|
| S4a/S4b 机械搬迁正确性 | ✅ GO | 哈希链 + 独立重建 diff 审计 + gdb 同对象证据（t08） |
| S5a–S5e 纯移动等价性 | ✅ GO（带少量可解释适配） | 独立 token 复验：S5c/S5d/S5e 全同；S5a 除 `WarnSetterAfterStart`/`size_t` cast 外全同；S5b 有 `deps_` null 防御 + `node_id_` 重命名（Facade 装配下等价，§3.3.4） |
| S6 解散 + 61 API | ✅ GO | `verify_s6.py` 27/27 PASS；公有段逐字不变；codegen A/B 算法符号不变 |
| 单状态 / 单锁 / 线程归属 | ✅ PASS | 见 §2；0 残留字段；锁序静态与 TSan 证据 |
| wire / disk / CMake 不变 | ✅ PASS | 逐字节/逐 token 复核，见 §5 |
| Linux 全量 CI + coverage | ✅ PASS（一次全绿） | run4 14/14；三次失败 flake 归因与 T17 修复 |
| 测试门禁 DoD §6.2 | ❌ 未满足 | target 覆盖、定向测试、facade 测试、T09/R5 测试缺口 |
| Windows 功能面 | 🟨 条件性 PASS | T18：R1/R3 与 post-T06 基线完全一致（177/0/4）；R2 仅 1 个既有墙钟 flake；无 Windows TSan |
| 回滚 / 可追溯 DoD §6.5 | ❌ 未满足 | T07 无证据；R5c_before 缺失；部分归档 diff 不可重放；无 R4a–R6 MANIFEST+patches |

### 0.2 审计快照、并发任务与只读声明

本审计进行期间，以下并行任务对工作区产生了**非本审计的写入**，均已在本报告中登记：

| 任务 | 写入内容 | 时间 | 对审计的影响 |
|---|---|---|---|
| `t17-flake-fix` | `src/include/replication/in_memory_raft_transport.h`（4 计数改 atomic）、`test/replica/raft_p0_regression_test.cpp`（断言改 WaitUntil） | 20:19:02 / 20:19:13 | 测试层；核心 4 文件 SHA256 不变；T17 自身证据包 `artifacts/ci/t17_tsan_flake/` |
| `t19-docs` | `docs/整合/00_总纲.md`、`11`–`19` 回填、新建 `20_Phase4完成报告.md` | 20:28–20:40 | 文档层；不改变代码结论 |
| `t18-windows-post-s6` | `build/` 重建产物（82 test exe + 13 tools）、`artifacts/ci/t18_windows_post_s6/**` | 20:18–20:41 | **build/ 被重建**（非本审计）；Windows 证据补全，见 §7 |

- **本审计只读**：所有命令均为 read/grep/diff/hash/patch 到临时目录；源码、测试、CMake、build 未被本审计写入。
- **审计快照（20:45）核心 4 文件**（= R6_after）：
  - `raft_node.h` `d84264e8db8fd63380e91f3e0bc7d0f158e97dfb2ae768762d71a10b16b19a86`
  - `raft_node.cpp` `d757cc5dac94b0dc6f2493eb12fa047950834d2a2f775776c08f428189a28eca`
  - `tcp_transport.h` `193826625e5ce3f2d6740d478fc4e1d4ba52a884e582dd5eb97caa9c3e0ff126`
  - `tcp_transport.cpp` `01f49201ff732e5541a3bb61a6ada8da61970b2437f39e7dbd6c1de6f34603d7`
- **审计快照测试层**（T17 后，非 R6_after）：`in_memory_raft_transport.h` `7b9fc289…`、
  `raft_p0_regression_test.cpp` `5294e3e9…`；R6_after 之后**无生产代码改动**。

---

## 1. 审计范围、方法与不变量

### 1.1 范围

- 代码：`src/include/replication/raft_node.h`、`src/replication/raft_node.cpp`、
  `src/include/replication/tcp_transport.h`、`src/replication/tcp_transport.cpp`（4 个核心文件）；
  只读抽查 `snapshot_service.*`、`snapshot_store.*`、`wal_*`、`raft_messages.h`、`client_messages.h`、
  `src/bustub_replica/`、`tools/`、`test/` 与 `scripts/`。
- 证据：`artifacts/ci/t08_s4b`、`t10_s5a`、`t11_s5b`、`t12_s5c`、`t13_s5d`、`t14_s5e`、`t16_s6`、
  `artifacts/rollback/R0/R0b/R3_after/patches`、`artifacts/ci/t17_tsan_flake`、`t18_windows_post_s6`，
  以及 `t02w_post_t06`、`t06_linux_ci`、`fix-t05t`、`b9`、`t17f` 等 S4 前基线。
- 文档：doc12–doc20，重点 doc17 §6（DoD）、doc19（S4 入口）、doc20（完成报告）。

### 1.2 审计方法（证据驱动，可复现）

1. **哈希链**：逐段读取各 evidence 的 `before/after.sha256`，与下一段 `before` 或工作区实际文件复核。
2. **Diff 重建**：对 S4a 用 `R3_after + patches/T05T_on_R3_after.diff` 重建基准；
   对 t08/t11/t12/t13/t14/t16 用 `git apply/patch` 到临时目录重放归档 diff，与相邻快照对比。
3. **Token 等价复验**：把 t13/t14/t12 的 `verify_move.py` / `verify_s5e.py` 适配到
   "已重建的 before/after 快照"后独立重跑（不依赖已丢失的 `%TEMP%` 备份）。
4. **静态反证**：`grep` 单状态/单锁/残留/指标/线程/依赖；统计行数与锁获取点。
5. **日志复算**：解析 `tmp_full` 164 个 stage 日志，复算 base/ASan/TSan/UBSan 用例数、
   `WARNING: ThreadSanitizer`、`FAILED`；从 `ci_cov_repl.info` 独立复算行/函数覆盖率。
6. **目标码 A/B 复核**：用 `readelf -sW` 重算 S6 前后 `raft_node.o` / `tcp_transport.o` 的符号尺寸差异。
7. **Windows 复核**：读取 T18 的 `summary.json`、`REPORT.md`、三轮 39 target 的 XML/stdout，
   复核 181/177/0/4 与唯一的墙钟 flake。
8. **文档对账**：把 doc20 的每个关键数字与上述独立复算对齐；对不一致处标注。

### 1.3 审计不变量

- 源码在审计期间不被修改（核心 4 文件哈希前后一致）。
- 结论只引用可复现证据；无法复现/缺失证据的项显式标 "未验证/证据缺口"，不默认全绿。

---

## 2. Q1：RaftNode / ReplicaServer 职责、61 公共 API、单状态/单锁、线程归属

### 2.1 职责边界（最终树实测）

| 模块 | 文件 / 行数 | 拥有的职责 | 不拥有的职责 |
|---|---|---|---|
| `RaftNode` | `raft_node.h` 599 行 / `raft_node.cpp` 1557 行 | Raft 算法（选举/PreVote/复制/commit/apply/ReadIndex/lease/v1 快照安装/启动恢复）、全部 Raft 状态、唯一 Raft 锁、Raft 线程、Raft 指标、快照/持久化依赖借用（`RaftDeps` 15 个钩子） | 网络 socket/accept/worker、wire 编解码、装配 setter、SQL handler、HTTP、生命周期状态机、指标注册、`SnapshotService` 本体 |
| `ReplicaServer`（Facade） | `tcp_transport.h` 660 行 / `tcp_transport.cpp` 2463 行（约 1078 行 wire + Facade + TcpTransport 客户端） | 网络服务、wire 编解码、装配/依赖所有权、生命周期、SQL 分发、指标注册、公有 API 兼容转发、v2 分块安装编排（`InstallSnapshotChunk` 持 `ApplyLatch` 调 `SnapshotService`） | **Raft 状态字段 = 0**；Raft 算法方法体 = 0（只有转发） |
| `SnapshotService` / `StateMachineHost` / `WalWriter` / `HardState` / `SnapshotStore` / `SnapshotFile` | 未在 S4–S6 修改 | 快照 take/send/load/install、状态机串行化、WAL/硬状态/快照存储 | — |

**关键职责迁移证据**：
- `ReplicaServer::StartRaft/StopRaft` 已是一行转发（`tcp_transport.cpp:1566,1568`），线程对象
  `raft_thread_` 在 `RaftNode`（`raft_node.h:560`）；`StartRaft` 创建线程、`StopRaft` 置
  `raft_stop_` 后 join（`raft_node.cpp:747-788`）。
- `ReplicaServer` 构造期只做装配：`SetNodeId`、`Deps().stopping`、13 个 `SnapshotContext` lambda、
  snapshot metrics、`RaftDeps` 15 个借用钩子（`tcp_transport.cpp:1127-1183`）。
- 算法路径方法体全部在 `raft_node.cpp`：`RecoverFromWal`（271）、`ApplyCommitted`（387）、
  `InstallSnapshot`（427）、`Vote`（561）、`AppendEntries`（618）、`StartRaft/StopRaft`（747/771）、
  `RaftLoop`（789）、`StartElection`（839）、`ReplicateOnce`（1033）、`Propose`（1140）、`Query`（1239）。

### 2.2 61 个兼容公有 API（独立复核）

- `class ReplicaServer` 公有段共 **65 条声明**：2 个构造/析构 + 2 个 deleted 拷贝操作 + **61 个兼容 API**。
  `artifacts/ci/t16_s6/public_api_61.txt` 实际列出 65 行编号，差额正是 4 条特殊成员；
  `verify_s6.py` 的判据 `len(pub)-4 == 61` 与实测一致。
- **独立复跑**：`python3 artifacts/ci/t16_s6/verify_s6.py . artifacts/ci/t16_s6/before`
  → **27/27 PASS**，其中"公有方法声明逐字不变（65 条含 ctor/dtor/copy-assign）"、
  "兼容公有 API = 61"、"公有段（去注释）逐字不变"全部 PASS。
- **与 S4a 基线对比**：对 S4a 完成树（`t08_s4b/before/tcp_transport.h`）公有段与最终树公有段
  逐声明对比：签名集合不变；仅 7 个内联函数体由直写 `raft_core_.x` 改为经 RaftNode 转发/同步
  （`SetSnapshotFile`、`SetHardState` 增加 `deps` 同步；`PersistErrors/LeaseReads/LeaseFallbacks/
  SetHeartbeatMs/SetElectionTimeoutMs` 改转发）。**结论：61 API 源码/行为兼容成立**（分组清单见 §2.2.1）。

#### 2.2.1 61 个 API 分组（按 `public_api_61.txt` 编号 5–65，共 61）

| 组 | 个数 | API |
|---|---:|---|
| 生命周期/网络/诊断 | 13 | Start、Stop、StartRaft、StopRaft、Shutdown、Id、Port、ConnectionCount、MaxConnections、SetMaxConnections、RejectedCount、RequestCount、Stats |
| Raft 观测 | 15 | LogSize、CommitIndex、Term、InMemoryLogSize、LastApplied、CurrentTermCommitted、GetRole、LeaderId、PeerMatchIndex、PeerNextIndex、PeerLastAckSeconds、PersistErrors、LeaseValid、LeaseReads、LeaseFallbacks |
| 持久化/硬状态 | 7 | SetWalStorage、SetWalFile、RecoverFromWal、CompactWal、WalFsyncCount、SetHardState、LoadHardState |
| 快照 | 8 | SetSnapshotFile、SetSnapshotStore、TakeSnapshot、SnapshotIndex、SnapshotBytes、SetSnapshotChunkBudget、InstallSnapshot、InstallSnapshotChunk |
| 状态机/SQL | 3 | SetStateMachine、SetSqlHandler、HandleSql |
| 配置/传输/认证/lease | 11 | SetClusterPorts、SetTransport、SetAuthToken、SetFaultInjectionEnabled、SetLeaseReadEnabled、SetLeaseDurationMs、SetMaxClockDriftMs、SetBindAddress、SetHeartbeatMs、SetElectionTimeoutMs、SetMetrics |
| 客户端操作 | 3 | Vote、Propose、Query |
| 故障注入 RPC | 1 | SetPeerFaults |

### 2.3 单状态（唯一真相）

- `RaftNode` 私有字段区（`raft_node.h:475-597`）共 43 个字段：**40 个 Raft 状态/锁/指标字段**
  （锁 4、状态/下标/时间点/租约等、5 Counter + 2 Histogram） + `node_id_`/`bound_log_`/`deps_`
  3 个绑定字段。40 个与 doc20 口径一致（独立计数 44 行声明 − 3 绑定字段 − `};` = 40）。
- `RaftState` 实例全仓唯一：`grep -rn "RaftState"` 只命中 `raft_state.h`（类定义）与
  `raft_node.h:559`（成员）。
- 旧字段 0 残留：`role_`/`current_term_`/`voted_for_`/`leader_id_` 作为字段名全仓 0；
  `ReplicaServer` 中 `RaftState raft_state_`、`std::mutex latch_`、`LogStore log_`、`commit_index_` 等 0 命中。
- 反证：`grep -rn "RaftCore\|raft_core_\|MutableCore" src/ test/ tools/` → **0 命中**；
  `grep -n "RaftState raft_state_\|std::mutex latch_;\|LogStore log_" src/include/replication/tcp_transport.h`
  → **0 命中**。
- 指标对象：RaftNode 独占 5 Counter + 2 Histogram（`wal_compactions_total_`、lease 3 counter、
  `appends_total_` 等）。**Facade 仍拥有 6 个快照指标对象**（`snapshots_total_` 等）并把
  `snapshot_send_latency_`/`install_snapshots_total_` 借给 RaftNode（`RaftDeps` 指针）——
  这是 doc15 C15-7/9/B1 的"地址稳定 + 锁外注册"设计，**不是第二份 Raft 状态**；但"所有指标对象都归
  RaftNode"的说法不成立，doc20 §3.2 需精确表述。

### 2.4 单锁（唯一保护 RaftState 的锁）

| 锁 | 归属 | 保护对象 | 获取点（最终树） | 说明 |
|---|---|---|---:|---|
| `latch_` | RaftNode | 全部非原子 Raft 状态（role/term/vote/leader、log、commit/applied、next/match、lease、配置、指标等） | RaftNode 66 + Facade 7（`raft_node_.Latch()`） | 全仓唯一保护 RaftState 的 mutex；S4b 用 gdb 证明与原 `ReplicaServer::latch_` 是同一对象（t08 `logs/gdb_alias_proof.log`：`raft_core_`、`core_`、`&latch_` 地址相同） |
| `apply_latch_` | RaftNode | 整条 follower AppendEntries / v1 全量安装 / v2 分块安装（经 Facade `InstallSnapshotChunk`） | RaftNode 2 + Facade 1 | 与 `latch_` 的偏序：`apply_latch_ → apply_mutex_ → latch_ → StateMachineHost::latch_` |
| `apply_mutex_` | RaftNode | `ApplyCommitted` 的"读 last_applied → 取 entries → ApplyBatch → 写回" | 1（`raft_node.cpp:400`） | R-INV-08 修复；`ApplyBatch` 在 `latch_` 外 |
| `log_append_latch_` | RaftNode | leader 侧 `log_.Append + wal_writer_->Append` 顺序临界区（P0-2） | 2 | 不与 `apply_latch_` 合并（doc12 R13） |

- 锁序（写在 `tcp_transport.h:101-136` 与 `raft_node.h:481-488`）：唯一合法嵌套
  `apply_latch_/apply_mutex_ → latch_ → StateMachineHost::latch_`；快照路径
  `apply_latch_ → snapshot_stage_latch_ → latch_`；禁止 7 条反向边。
- 独立静态复核：`raft_state_` 的写点所在方法均位于 `latch_` 区（`PersistHardStateLocked`、
  `BecomeFollowerLocked`、`StepDownLocked`、`AdvanceCommitLocked`、`Vote`、`AppendEntries`、
  选举/复制路径）；仅 `State()` 访问器返回引用、`NextIndex()/MatchIndex()/LastAck()/SetCommitIndex/
  SetLastApplied/SetClusterSize` 为**无锁测试/装配 API**，当前调用面在 Facade 内均持锁、在测试内单线程
  （见 R-09）。
- TSan 证据：t16 run4 38 target × 213 用例 **0 racing report**；T17 修复后目标级 80 次 TSan 迭代 0 警告。

### 2.5 线程归属

| 线程 | 创建/拥有者 | 入口 | 说明 |
|---|---|---|---|
| accept 线程 `ReplicaServer::thread_` | ReplicaServer | `ServeLoop`（`tcp_transport.cpp:1682`） | `tls_server_thread = this` 标记 |
| 每连接 worker `ReplicaServer::workers_` | ReplicaServer | `ServeConnection`（`tcp_transport.cpp:1728`） | 每连接一个 `std::thread`，`ReapWorkers` 回收 |
| Raft 定时器线程 `RaftNode::raft_thread_` | **RaftNode** | `RaftNode::StartRaft` 创建 / `StopRaft` join（`raft_node.cpp:747-788`） | `RaftDeps::mark_server_thread` 把 `tls_server_thread` 置为本 server；`is_server_thread` 防自停 |
| WalWriter IO 线程 `WalWriter::thread_` | 由 `ReplicaServer::wal_writer_` 拥有 | `WalWriter::Start/Stop` | `Shutdown` 最后调用 `wal_writer_->Stop()` |
| HTTP 线程 `HttpServer::thread_` | 外部 app（不在 ReplicaServer 内） | `HttpServer::Start/Stop` | C15-9：registry 生命周期包住 server，HTTP 先停 |
| ReplicatedWal worker/ticker | 独立模块（未参与 S4–S6） | — | 不属本次搬迁 |

- `ReplicaServer::Shutdown` 顺序（`tcp_transport.cpp:1570-1593`）：`stopping_=true → StopRaft() →
  Stop() → wal_writer_->Stop() → shutdown_done_`；`~ReplicaServer` 调 `Shutdown()`，因此 Facade 场景
  不会有 joinable 的 raft 线程被析构。
- **残留风险**：`RaftNode` 自身**没有析构函数**（`grep "~RaftNode"` 0 命中）。若未来绕过 Facade 直接
  构造 `RaftNode` 并调用 `StartRaft` 后未 `StopRaft` 就析构，`std::thread` 析构会 `std::terminate`；
  当前所有 StartRaft 调用面都经 ReplicaServer（其析构已 Shutdown），故不是当前缺陷，登记 R-09。

### 2.6 Q1 判定

**PASS**：职责迁移、61 API、单状态、单锁、线程归属均成立；发现 1 个 API 设计隐患（无锁访问器/
RaftNode 无析构 join）与 1 个指标归属表述不精确，均为 P3/P2 记录项，不阻塞结构目标。

---

## 3. Q2：S4a/S4b/S5a–S5e/S6 的 diff 与证据（artifacts/ci/t07…t16）

### 3.1 证据目录映射与缺口（**重要**）

任务描述中的 `t07…t16` 与磁盘实际不一致，必须先纠正口径：

| 计划编号（doc17） | 实际证据目录 | 状态 |
|---|---|---|
| T07 = S4a（`RaftCore` 聚合） | **`artifacts/ci/t07*` 不存在** | ❌ **无独立证据**；只能从 `t08_s4b/before`（=S4a 完成树）+ `R3_after` + `T05T` 补丁重建 |
| T08 = S4b（所有权迁移） | `artifacts/ci/t08_s4b/` | ✅ 有 before/after + changes.patch + 测试日志 + gdb 证据 |
| T09 = S5 前置正确性 | **`t09*` 不存在** | ❌ **未执行**（R-SNAP-10/R-INV-06/09 仍开放，见 §8） |
| T10 = S5a | `artifacts/ci/t10_s5a/` | ✅（before + after.sha256 + 日志；无合并 diff） |
| T11 = S5b | `artifacts/ci/t11_s5b/` | ✅（before + after + 日志 + 只保留 Facade 侧部分 diff） |
| T12 = S5c | `artifacts/ci/t12_s5c/` | 🟨 **after.sha256 + 日志 + final.diff，但 `before/` 目录不存在**（只有 before.sha256） |
| T13 = S5d | `artifacts/ci/t13_s5d/` | ✅（before + final.diff 可重放 + token 脚本 + 日志） |
| T14 = R5（lease/ReadIndex） | **被实际用于 S5e**（`artifacts/ci/t14_s5e/`） | ⚠️ **编号偏差**：R5 未执行；S5e 借用了 T14 目录名 |
| T15 = S5e | 无 `t15*`；S5e 实际在 `t14_s5e` | ⚠️ 编号偏差（内容完成，编号缺失） |
| T16 = S6 | `artifacts/ci/t16_s6/` | ✅（before/after + verify 脚本 + full CI） |

> **结论**：`t07/t09/t15` 三个任务卡在证据层"不存在"；其中 **T09 是实质未执行**，T15 是被
> S5e（以 t14 目录）替代，T07 只完成了代码、未完成证据归档。doc20 §1.2 只解释了 S5e/S6 拆分，
> **未解释 T07 证据缺口与 T09/T14/R5 跳过**，需在最终交付文档补正。

### 3.2 哈希链（逐段实测）

四列顺序：`tcp_transport.h / raft_node.h / tcp_transport.cpp / raft_node.cpp`（均取 SHA256 前 12 位）。

| 树 | tcp_transport.h | raft_node.h | tcp_transport.cpp | raft_node.cpp |
|---|---|---|---|---|
| R3_after（S4 入口，CRLF） | 1c5fc1c3312e | fa87a9a24487 | 980829554c4a | 7945c2544700 |
| R3_after + T05T（重建） | 998675bbbd71 | fa87a9a24487 | 39c21d7c4ada | 7945c2544700 |
| t08_before（S4a 后） | 9e50a2d1e0d6 | fa87a9a24487 | 47f8373eb3a3 | 7945c2544700 |
| t08_after = t10_before | bafa2b3518f4 | fbde94673cc4 | 47f8373eb3a3 | 1d94c155902b |
| t10_after = t11_before | 655e239349e4 | 9fa64f9bfb2c | 8c44a7ec345a | e654f8216158 |
| t11_after = t12_before | a577799fbd1a | 769bb850f652 | b1831f0e1429 | 599a0df7a4c6 |
| t12_after = t13_before | 051700941814 | 1f60b7f2ae9a | 0168321ee073 | 32483746ea94 |
| t13_after = t14_before | daa6376a72d6 | bd6067fd0f36 | 54b77ce72fb1 | d85dbdbf1aea |
| t14_after = t16_before | b138ff9c9fb9 | 5b964f107cd3 | f458948a29a3 | 4d4ee56ae041 |
| t16_after = **当前树** | **193826625e5c** | **d84264e8db8f** | **01f49201ff73** | **d757cc5dac94** |

复核结果：**9/9 段相邻哈希相等**；`t16_s6/after.sha256` 与当前树 4 文件逐字节一致。
证据强度：哈希链本身 A+；但它证明的是"树状态一致"，不等于"每步行为等价"，后者见 §3.3。

### 3.3 逐步 diff 审计（目标 → 独立复验 → 结论）

#### 3.3.1 S4a（T07，无证据目录）

- **重建**：把 `artifacts/rollback/R3_after_20261127/files/` 复制到临时目录，叠加
  `patches/T05T_on_R3_after.diff`（该补丁 `git apply --check` OK），得到 S4a 的 before。
  重建后 `raft_node.h`/`raft_node.cpp` 与 `t08_s4b/before` 完全一致；`tcp_transport.*` 不同，
  差异即 S4a 改动。
- **独立 diff 审计**（`diff -u` 重建基准 → t08/before）：
  - `tcp_transport.cpp`：**417 行删除/417 行新增，全部是 `raft_core_.` 前缀替换**（227 种不同代码行；
    归一化后 `removed == added`，无任何控制流/常量/顺序变化）；行数 3613→3613。
  - `tcp_transport.h`：+166/−135 行；结构为"新增 `struct RaftCore`（120 行）+ 注释/声明搬移"；
    代码行级 only-changed 为 7 删/10 增（`LogStore log_`、6 个内联 helper 改 `raft_core_.x`、
    新增 `struct RaftCore {`/`};`/`RaftCore raft_core_;`），其余为注释与字段行"从 class 移到 struct"的净零变化。
  - `raft_node.h/.cpp`：**未改**（与 R3_after 哈希相同）。
- **结论**：S4a 是**纯机械聚合**，静态等价性可证；**但没有 T07 的证据目录、无 S4a 当时的构建/测试日志**，
  运行时验收只能由 T08 的基线构建间接覆盖。证据等级 **C+（可从其他证据重建，但不可直接复现 T07 验收）**。

#### 3.3.2 S4b（T08）

- **diff**：`t08_s4b/changes.patch`（3 文件：tcp_transport.h / raft_node.h / raft_node.cpp；
  `tcp_transport.cpp` 逐字节未变，哈希 47f8373e 前后一致）。
- **独立复验**：
  - 结构：`struct RaftCore` 从 `tcp_transport.h` 删除 → 移入 `raft_node.h`；`ReplicaServer` 增加
    `RaftNode raft_node_;` + `RaftCore &raft_core_{raft_node_.MutableCore()}`；`RaftNode` 拥有 `core_`
    并删除自有重复状态成员；`tcp_transport.cpp` 字节不变。
  - 运行时 gdb 证据（t08 README + `logs/gdb_alias_proof.log`）：`raft_core_`、`raft_node_.core_`、
    `&latch_` 地址相同（`0x5555556438f8`），log/commit/raft_state/next_index 地址相同 → 同一状态、同一把锁。
  - 测试：5 target 31 用例 ×2 轮 PASS；`raft_node_test` 23/23 PASS；构建 0 error。
- **证据问题**：`changes.patch` 不能直接重放——在 `t08_s4b/before` 上 `git apply --check` 失败
  （报 "corrupt patch"），GNU patch 失败 2 个 hunk。原因是归档 diff 的空上下文行被剥离/生成后注释同步
  未重生成（§3.4）。**哈希链与 before 快照仍使结论可验证**。
- **结论**：diff 内容与 README 一致，S4b 语义正确；证据等级 **B+**（patch 不可重放，扣分）。

#### 3.3.3 S5a（T10）

- 迁移 19 个观测/配置/lease 方法体；Facade 保留同名公有转发；新增 `SetNodeId/NodeId`。
- **独立复验**：逐方法 token 对比 t10_before 与 t11_before（去掉注释/空白、`raft_core_.` 前缀归一）：
  `CommitIndex/LastApplied/GetRole/LeaderId/Term/LeaseValid/CurrentTermCommitted` 等 **逐 token 全同**；
  `LogSize/InMemoryLogSize` 由 `log_` 改为 `Log()`（等价访问器）；Peer 观测方法增加 `static_cast<std::size_t>`
  （仅类型转换，防有符号/无符号告警）；`SetClusterPorts`/lease setters 在 Facade 侧保留
  `WarnSetterAfterStart(...)`（生命周期诊断，设计如此）。
- 测试：6 target 54 用例 + s4_lifecycle 7 + metrics 3 = 64；构建 0 warning。
- **证据等级 B+**：before/after 哈希 + 日志完整；无合并 `final.diff`（只有验证记录），但源码可逐方法重建。

#### 3.3.4 S5b（T11）

- 迁移 10 个持久化/commit/apply/GC/v1 安装/恢复方法；新增 5 个 `RaftDeps` 借用字段。
- **独立复验**：token 对比 `t11_before`（Facade）与 S5c-after 快照中的 `RaftNode::*`：
  `PersistHardStateLocked` 356、`LoadHardState` 288、`CompactWal` 578、`WalFsyncCount` 95、
  `ApplyCommitted` 655、`AdvanceCommitLocked` 329 token **全同**；`RecoverFromWal`/`InstallSnapshot`
  有**新增 `deps_.snapshot_service != nullptr` 防御**（deps 为空时不 SetPosition，Facade 装配下恒非空，
  等价；RaftNode 独立构造时有意义），`MajorityIndexLocked`/`ResetElectionDeadlineLocked` 的 `id_ →
  node_id_` 为等价重命名。
- 测试：8 target 48 + 10 target 71 + `multi_node_test` ×10；构建 0 warning。
- **证据等级 B**：before/after 哈希、测试日志充分；**无完整 final.diff / token 脚本归档**；
  上述 3 处非纯 token 适配未在 SUMMARY 逐条登记（但有 `RaftDeps` nullptr 语义说明）。

#### 3.3.5 S5c（T12）

- 迁移 `Vote`、`Apply→AppendEntries`、`BecomeFollowerLocked`、`StepDownLocked`。
- **独立复验**：用"t13_before + 反向 t12 final.diff"重建 S5c-before（raft 文件有 2 个 hunk 失败，tcp 文件可重建、
  行尾归一后内容一致），再跑适配后的 `verify_move.py`：`AppendEntries` **2821 token 全同**、`Vote` 1335 全同、
  降级 383 全同。
- 测试：6 target 29/29 + 重复轮；`raft_p0_regression_test` 6/6；构建 0 warning。
- **证据问题**：`artifacts/ci/t12_s5c/before/` **目录不存在**（只有 before.sha256）；`final.diff` 不能直接
  按 before 重放；token 脚本硬编码已丢失的 `%TEMP%\t12_backup`。**R5c 的回滚材料缺失**。
- **证据等级 C+**（内容结论可用反向重建+token 复验确认，但归档材料不完整）。

#### 3.3.6 S5d（T13）

- 迁移 `RaftLoop/StartElection/ReplicateOnce/Propose/Query/StartRaft/StopRaft`，线程对象归 RaftNode；
  新增 `RaftDeps` 钩子（`snapshot_send_latency`/`fill_append_entries`/`lifecycle_latch`/线程标记/
  `raft_start_allowed`）。
- **独立复验**：`t13_s5d/final.diff` 用 `git apply` **干净重放到 t14_before（12/12 hunk）**；
  适配后的 `verify_move.py` 对 7 个函数 token 比较：`StartRaft` 417、`StopRaft` 263、`RaftLoop` 1096、
  `StartElection` 4875、`ReplicateOnce` 2728、`Propose` 2679、`Query` 3265 **全同（VERIFY_MOVE_OK）**。
- 测试：7 target 32/32 ×2 + `multi_node` ×10 + `s4_lifecycle` 7/7 + `raft_p0` 6/6。
- **证据问题**：S5d 期间 `tcp_transport.h/.cpp` 的换行符由 **CRLF 被转为 LF**（t13_before CRLF →
  t14_before LF），导致 t13 diff 对这两个文件表现为整文件重写（700/3151 行）；t13 SUMMARY 未显式登记
  该 whitespace 变更。最终树 LF，无功能影响，但属"非纯移动"的格式变化（R-06）。
- **证据等级 A−**（before/after/diff/token/测试齐全且 diff 可重放；扣分项为脚本硬编码路径与 CRLF 未登记）。

#### 3.3.7 S5e（T14 目录名）

- 删除 `ReplicaServer::raft_core_` 引用别名与 `MutableCore()`；19 个访问器/命令；`raft_core_` 清零。
- **独立复验**：适配路径后重跑 `verify_s5e.py`（before=t14_before，after=t16_before）→ **VERIFY_OK**：
  11 个快照回调 token 全同（18/36/22/28/40/105/62/165/22/22/22）；
  Facade latch 获取点 20→7（−13 符合设计）；`apply_latch_` 1→1；raft_node `core_.latch_` +10；
  行数 708→708 / 2580→2506 / 537→611 / 1423→1557 与 SUMMARY 一致。
- 测试：8 target 41/41 ×2 + 15 附加 target 60/60 + unit 36/36。
- **证据问题**：`final.diff` 的 tcp 文件部分有归档时空上下文行被剥离的问题，不能直接重放；但 verify
  脚本可独立重跑，结论可靠。
- **证据等级 A−**。

#### 3.3.8 S6（T16）

- 解散 `struct RaftCore` / `core_`：40 字段直接成为 RaftNode 私有成员；删除 friend 与 10 个死私有转发；
  清理注释；61 API 定版。
- **独立复验**：
  - `verify_s6.py` 27/27 PASS（本次运行）。
  - **codegen A/B 独立复算**（`readelf -sW` 重算 `codegen_ab/*.o`）：
    `raft_node.o` 429 symbols 前后各 429；只有 `RaftNode` 构造/析构及 2 个 `vector_base` 析构尺寸变化
    （构造 +1850B 是 `RaftCore` 构造/析构内联），其余 423 个符号尺寸不变；
    `tcp_transport.o` 803→769 symbols，删除的 56 个中 10 个为 `ReplicaServer::*Locked/RaftLoop/...` 死转发
    （每个 45–74B），其余为字段/构造/析构布局；`ReplicaServer::~ReplicaServer` −144B；
    `./text`/`./rodata` 变化可用符号解释。**Raft 算法函数符号尺寸零变化** → 支持"不改变算法路径"。
  - `final.diff` 中 `raft_node.h/.cpp` 可精确重放（与当前树哈希一致）；`tcp_transport.*` 部分 1 hunk
    因归档空上下文行/注释同步而失败（同 §3.4）。
- 测试：5 关键 target 35/35；quick CI 7/7（80s）；full CI 14/14 PASS（308s，run4）。
- **证据等级 A**（证据最完整；扣分：diff 部分不可重放、full CI 有 3 次 flake 历史、`build_key.log` 中
  6 条预存 warning 与 SUMMARY "0 warning"表述不一致）。

### 3.4 归档 diff 的可重放性（独立抽测）

把每个 evidence 的 patch 应用到"归档 before"临时目录（`git apply --check` / `patch -p0`）：

| 证据 diff | 结果 | 说明 |
|---|---|---|
| `t08_s4b/changes.patch` | ❌ 不可重放 | 空上下文行被剥离 + 生成后注释同步；之前/之后快照哈希仍可验证 |
| `t11_s5b/tcp_transport.cpp.diff` | ✅ 可重放（仅 Facade 部分） | 无完整 4 文件 diff |
| `t12_s5c/final.diff` | ❌ 不可重放（且 before/ 缺失） | 反向重建亦只能部分恢复 |
| `t13_s5d/final.diff` | ✅ 12/12 hunk 可重放 → t14_before 哈希全对 | 唯一"完整可重放"的组合 diff |
| `t14_s5e/final.diff` | 🟨 tcp_transport.* 可重放；raft_node.* 部分失败 | raft 文件在 diff 生成后有注释同步，导致上下文过期 |
| `t16_s6/final.diff` | 🟨 raft_node.* 可重放；tcp_transport.* 部分失败 | 与 §3.3.8 一致 |

根因（已定位）：部分归档 diff 中，原本"仅含一个空格"的空白上下文行在保存时被按"去尾随空白"处理成空行，
统一 diff 解析器将其视为非法行；另有 diff 在生成后又发生"仅注释同步"的编辑，导致上下文过期。
**影响**：doc17 §6.5 的"patch 可 `patch -p1 -R` 反向应用"与 T18 "补丁链重放"要求，在归档材料上**不成立**；
但源码内容可由 before/after 快照与哈希链恢复，因此是**证据打包缺陷（P2）而非代码缺陷**。

### 3.5 Q2 判定

**结构迁移等价性 GO**（S4a 纯机械、S4b 同对象证明、S5c–S5e token 全同、S5a/S5b 已登记适配）；
**证据链完整性 CONDITIONAL**：哈希链 A+，但 T07 无证据、R5c_before 缺失、部分 diff 不可重放、CRLF 未登记。

---

## 4. Q3：ReplicaServer 是否仍有内部 Raft 方法/字段

### 4.1 字段

- **Raft 状态字段：0**。`tcp_transport.h` 中 `ReplicaServer` 的字段仅：
  `id_/port_/bind_address_`、`RaftNode raft_node_`、依赖所有权（`wal_storage_`、`snapshot_file_`、
  `hard_state_`、`wal_writer_`、`state_machine_host_`、`snapshot_service_`、`snapshot_store_`、`sql_handler_`）、
  生命周期/网络（`lifecycle_latch_`、`lifecycle_`、`shutdown_latch_`、`shutdown_done_`、`stopping_`、
  `thread_`、`stop_`、`stopped_`、`started_at_`、`listen_socket_`、`connections_latch_`、`connections_`、
  `workers_`、`max_connections_`、`requests_`、`rejected_`、`auth_token_`、`fault_injection_enabled_`）、
  指标注册字段（`metrics_`、`snapshots_total_` 等 6 个快照指标、`requests_total_`、`rejected_total_`）。
  没有 `RaftState`、`latch_`、`apply_latch_`、`log_`、`commit_index_` 等 Raft 状态。
- 反证：`grep -nE "\b(latch_|apply_latch_|log_append_latch_|apply_mutex_|commit_index_|last_applied_|
  raft_state_|raft_thread_|...)\b" tcp_transport.h tcp_transport.cpp`（排除注释行）= **0 命中**。

### 4.2 方法

| 类别 | 最终树 | 说明 |
|---|---|---|
| Raft 算法方法体 | **0** | `RaftLoop/StartElection/ReplicateOnce/Propose/Query/StartRaft/StopRaft/ApplyCommitted/*Locked/PersistHardStateLocked` 均已迁走 |
| 私有 Raft 转发 | **1** | `ReplicaServer::Apply`（`tcp_transport.cpp:1678`）→ `raft_node_.AppendEntries(request)`；`ServeConnection` 分发仍需它（网络层适配，非算法） |
| 私有死代码 | **2** | `ReplicaServer::SendSnapshotToPeer`（:1406）、`ReplicaServer::LoadSnapshotForSend`（:1401）——全仓 0 调用者；S6 的"10 个死转发"清单未包含这两个（属快照包装，不在 Raft 转发范围），可清理（R-11） |
| 仍留 Facade 的 Raft 邻接编排 | **1** | `ReplicaServer::InstallSnapshotChunk`（:1408）：持 `raft_node_.ApplyLatch()` 调 `snapshot_service_->InstallChunk`；`SnapshotService` 未迁移，属计划内未迁部分 |
| 公有 Raft 转发 | **约 25** | Vote/InstallSnapshot/RecoverFromWal/CompactWal/LoadHardState/StartRaft/StopRaft/Propose/Query/GetRole/LeaderId/Term/CommitIndex/LastApplied/CurrentTermCommitted/LeaseValid/Peer*/SetClusterPorts/SetLease*/SetHeartbeatMs/SetElectionTimeoutMs/... 均为一行转发（61 API 兼容面） |
| 装配/网络/SQL/指标 | 其余 | 构造函数 13 个 SnapshotContext lambda、`Set*` setter、`ServeLoop/ServeConnection`、`HandleSql`、`SetMetrics`、`Shutdown`、`TakeSnapshot` 转发 |

**Q3 直接回答**：`ReplicaServer` **已无 Raft 状态字段**；**私有 Raft 算法方法体已清零**，仅剩 1 个网络分发转发
`Apply`、2 个无调用者的快照包装（死代码）与 1 个 `InstallSnapshotChunk` 快照编排；公有转发保留是为 61 API 兼容。

---

## 5. Q4：wire / disk / CMake 不变性

### 5.1 硬约束逐项复核（与 R3_after 基线 / S4a 树对比）

| 对象 | 判据 | 结果 |
|---|---|---|
| wire 编解码 | `Encode*/Decode*` + `FillAppendEntries`（39 个函数）与 S4a 树逐 token | **39/39 全同**；`kMagic=0x314C5242`、`kProtocolVersion=3` 未变 |
| 消息结构 | `raft_messages.h`、`client_messages.h`、`wal_record.h` | 与 R3_after **逐字节一致**（`raft_messages.h dc3d2a30…`、`wal_record.h b9c63bd0…`） |
| 磁盘格式 | `snapshot_store.h/.cpp`、`snapshot_service.h/.cpp`、`wal_writer.h/.cpp`、`wal_log/wal_file` | 与 R3_after **逐字节一致**；`SnapshotStore MANIFEST version=2` 未变 |
| CMake | `src/replication/CMakeLists.txt`、`CMakeLists.txt`、`test/CMakeLists.txt` | 与 R3_after 一致；根/测试 CMake mtime 分别 2026-04-02 / 2026-11-02，**未 reconfigure**（T18 确认 `build.ninja`/`CMakeCache.txt` mtime/hash 未变） |
| CI/脚本 | `scripts/linux/ci.sh`、`check_layers.sh`、`lint_docs.sh` | 与 R3_after **逐字节一致**（也意味着 S6-3 的"补 target/加依赖检查"**未执行**，见 R-04） |
| 快照/状态机模块 | `snapshot_service.*`、`snapshot_store.*`、`state_machine_host.*` | 未改（`snapshot_service.cpp` mtime 11:00、`snapshot_store.cpp` 10:20，早于 S4） |

### 5.2 变更文件全集（相对 R3_after 基线，含覆盖目录 13 个）

`artifacts/rollback/R3_after_20261127/files/` vs 当前工作区，逐文件 SHA256 对比：

- **被修改 6 个**：`raft_node.h/.cpp`、`tcp_transport.h/.cpp`（S4–S6，R6_after）；
  `in_memory_raft_transport.h`、`test/replica/raft_p0_regression_test.cpp`（**T17 后新增**，非 S4–S6）。
- **新增 3 个**：`test/replica/s4_lifecycle_regression_test.cpp`（T05T/S4-B0-1，S4 前新增，未进 CI）、
  `docs/整合/18_Phase4终审.md`、`docs/整合/19_S4入口终审.md`（只读审计文档，R3 基线按约定排除）；
  （`docs/整合/20_Phase4完成报告.md`、本 `21` 为 R3 之后新文档，不在 R3 覆盖清单）。
- **缺失 0**。**没有第 5 个生产源码文件被改**。

### 5.3 Q4 判定

**PASS**：wire / disk / CMake 硬约束满足；S4–S6 只有 4 个核心文件变化，另有测试层 T17 的 2 文件。

---

## 6. Q5：现有测试与 coverage 证据是否足够

### 6.1 量化证据（独立复算）

| 项 | 独立复算结果 | 证据 |
|---|---|---|
| 全量 CI（Linux/WSL） | **14/14 阶段 PASS**，run4 308s（19:45–19:51） | `artifacts/ci/t16_s6/logs/ci_full_run4.log`、`.status.txt` |
| 每阶段用例数 | base/ASan/TSan/UBSan 各 **38 target、213 用例**（合计 852 次执行、0 失败） | `logs/tmp_full/ci_{base,asan,tsan,ubsan}_*.log` 解析 |
| TSan | 0 `WARNING: ThreadSanitizer`（run4，38 target） | 同上；run1/run2/run3 各有 1 个 stage flake（见 6.3） |
| ASan/UBSan/Valgrind | 0 报告；Valgrind 仅 `replication_protocol_test`（0 error/0 leak） | `ci_full_run4.log`、`ci_valgrind.log` |
| coverage（`src/replication`） | **79.93% 行 4264/5335**、函数 386/420=91.9%（lcov summary 写 92.0%/389/423，差 3 个函数为解析边界） | `logs/tmp_full/ci_cov_repl.info` 独立复算 |
| 关键 target | 5 个关键测试 35/35；`raft_node_test` 23、`raft_state_test` 9、`transport_port_test` 4、`s4_lifecycle` 7 | `t16_s6/logs/key_tests.log`、`t14_s5e/logs/*` |
| 全量 CI 的 flake 历史 | 4 次全量：run1 TSan `raft_p0`、run2 ASan 同一断言、run3 TSan `replication_concurrency` 选举超时、run4 PASS | `run_attempts.md`、`TSAN_FLAKE_ANALYSIS.md` |
| T17 flake 修复 | 修复前 12 次 6 race/5 失败；修复后 build-tsan 80 次迭代 0 warning/0 失败、build-linux 40 次、ASan 20 次全绿 | `artifacts/ci/t17_tsan_flake/` |
| Windows 功能 | T18 R1/R3 = **177 passed / 4 skipped / 0 failed**（= post-T06 基线）；R2 仅 1 个墙钟 flake；构建 0 error/0 warning | `t18_windows_post_s6/REPORT.md`、`summary.json`、run1–3 XML |
| 覆盖率细粒度 | `raft_node.cpp` 83.6% 行（833/997）/87.3% 函数；`tcp_transport.cpp` 76.2% 行（1156/1518）/89.9% 函数 | 同上 `.info` |

### 6.2 证据充分性的缺口（相对 doc17 §6.2/§6.3 DoD）

1. **CI target 覆盖不完整**：`test/recovery/*.cpp + test/replica/*.cpp = 40` 个；`ci.sh TARGETS` 仍 38，
   缺 `log_recovery_test`（1 例）、`s4_lifecycle_regression_test`（7 例）；**没有 `replica_facade_test`**
   （S6-2 计划新增，未创建）。Windows 的 T18 targets39 包含 `log_recovery_test`，但**不含
   `s4_lifecycle_regression_test`**（build.ninja 未 reconfigure），该测试只在 Linux 手动跑过。
2. **定向测试缺口**：doc17 §6.2 要求 T-LK-01..06、T-03/T-04/T-05/T-07/T-08/T-11/T-12/T-14/T-15 全部存在；
   实际仓库只有 `s4_lifecycle_regression_test` 中的 T-LK-01、T-LK-06（2 例）、T-11、T-12、T-14、C3（共 7 例）
    + **T-LK-02/03/04/05 不存在**；**T-03/T-04/T-05/T-15（T09 测试）不存在**；**T-09/T-10（R5）不存在**。
   其中 T-LK-04/05 与 R-SNAP-10/R-SNAP-01 相关，属于"修后绿"的门禁测试，因 T09 未执行而无法闭环。
3. **S6 计划收尾项未做**：S6-1 的 `Raft() -> RaftNode *` 访问器未添加；S6-2 新测试未写；
   S6-3 `ci.sh TARGETS`/`check_layers.sh` 未更新；S6-4 `/metrics` 前后名称 diff、工具实跑证据缺失
   （仅静态指标名集合 41 个一致，可部分替代；工具由 T18 构建+p4/p5 drill 间接覆盖）；S6-5 文档由 T19 完成。
4. **测试计数口径**：`ci_full_run4` 的 213 用例/阶段是有效执行数；但 doc20 的"852 次用例执行"是
   4 构建 × 213 的理论计数（实际每阶段的确 213），可复算成立；不是独立 852 个不同用例。
5. **full CI 稳定性**：4 次里只有 run4 全绿；T17 修复的是其中 `raft_p0` 的 flake（已有强证据），
   但 **T17 之后没有重新跑完整 `ci.sh`**；run3 的 `replication_concurrency_test` 选举超时没有定向修复
   证据。当前"全量 CI PASS"是"在旧测试树上的一次绿色"，不是"最终测试树的稳定全绿"。
6. **Windows 覆盖深度**：功能面无回归（177/0/4 与基线相同），但 34 个 POSIX-only 用例在 Windows 编译期
   被排除、4 个 runtime skip；无 Windows TSan；`multi_node/partition/prevote/replication_protocol`
   等核心并发用例的 Windows 覆盖为 0。C/C++ 代码路径的跨平台正确性仍主要靠 Linux。

### 6.3 结论

- **量化门槛（coverage ≥79%、sanitizer 0）**：满足（以 run4 为准）。
- **DoD 测试矩阵**：**不满足**（target 缺 2、facade 测试缺、定向测试缺 9 类）。
- **对"拆分正确性"的支撑**：够用——S4–S6 的等价性由 token/哈希/codegen A/B + 集成测试共同支撑，
  未发现功能回归；**对"最终交付 DoD"的支撑：不够**。
- **建议**：把 §8.2 的测试 must-fix 完成后再签"Phase 4 全量完成"。

---

## 7. Q6：Windows / Linux 差异

### 7.1 构建与测试对比

| 项 | Linux / WSL2（Ubuntu） | Windows（T18） |
|---|---|---|
| 平台/编译器 | WSL2 Ubuntu，g++ 15.2.0，CMake 4.2.3，Ninja 1.13.2 | Windows 10.0.26200，MinGW g++ 13.2.0，CMake 3.31.6，Ninja 1.12.1（**非 MSVC**） |
| 构建 | full CI build 0 error（T16 日志）；`build-linux` 增量 | `build/` 复用未重配；all 22/22、39 target 63/63、build-tests 44/44，**0 error/0 warning**；82/82 test exe + 13/13 tools 均为当前树重建；20:31:48 复跑 `ninja: no work to do` |
| 测试 | 38 target × 213 用例，4 构建 × 阶段 = 0 失败（run4） | 39 target、181 用例/轮：**R1 177/0/4、R2 176/1/4、R3 177/0/4**；功能面与 post-T06 基线一致 |
| 覆盖差异 | 全量 Raft 集群/协议用例（POSIX socket/fork/kill） | 34 个 POSIX-only 用例编译期排除 + 4 个 runtime skip + 1 个 Windows-only stub；合计 181 = 177+4，Linux 参考 214 = (181−1)+34 |
| TSan | 有（38 target，run4 0 race） | **无**（Windows 无 TSan；锁正确性只能信 Linux TSan + 代码结构） |
| 已知 flake | `raft_p0`（T17 已修）、`replication_concurrency` 选举超时（T16 run3） | `LogReplicationTest.TcpAsyncBatchingBeatsSync` 墙钟软断言（3 轮 1 次、隔离 10 次 1 次；确定性 round-trip 断言始终通过；测试源文件自 post-T06 **未改**） |
| 新测试 s4_lifecycle | 编译（build-linux 有 exe）但**不在 ci.sh**；手动 7/7 | **未构建**（build.ninja 早于文件创建，未 reconfigure） |
| 行尾 | 最终 4 文件 LF；中间 S4a–S5c 的 tcp_transport.* 为 CRLF，S5d 起统一 LF | 同源码 LF；MinGW 可编译 |

### 7.2 Windows 结论

- **功能无回归**：T18 R1/R3 与 post-T06 基线逐目标一致（39/39、177/0/4）；39 个 test exe 全部
  相对旧产物变化且三轮 SHA256 稳定 → 确实是最终树重链接。
- **构建无漂移**：540 文件清单构建前/后/测试后一致；CMake/build 配置未动；T17 的 2 个测试文件在
  构建窗口后段进入并已重新编译（T18 §1.2 已说明）。
- **唯一残留**：`TcpAsyncBatchingBeatsSync` 的墙钟上界 flake（Windows-only，测试自身注明"确定性指标是
  round-trip 次数"）；建议按 T18 §5 建议登记接受或后续改为确定性口径（R-08）。
- **限制**：Windows 无 TSan、无 34 个 POSIX-only 集群用例；`s4_lifecycle_regression_test` 未在 Windows
  构建/运行（build 未重配）——若要求"Windows 全 target 全绿"，需重新 configure 并把该测试纳入。

---

## 8. Q7：Phase 4 完成 GO/NO-GO 与残余风险

### 8.1 判定（双轴，避免把"结构完成"误读为"全量 DoD 完成"）

| 判定对象 | 结论 | 说明 |
|---|---|---|
| **S4/S5/S6 结构迁移完成** | **GO（PASS）** | 最终树 = R6_after；职责/单状态/单锁/61 API 全达成；S4a–S6 等价性独立复验通过；wire/disk/CMake 未变；Linux 全量 CI 绿；Windows 功能无回归 |
| **doc17 §6 全量 DoD / "Phase 4 全部完成"** | **NO-GO（Conditional，未满足）** | T09/T14 未执行；测试门禁缺 target/facade/定向测试；S6-1..S6-4 未做；T07 证据/R5c 回滚材料/部分 diff 可重放性缺失；T17 后未重跑 full CI；doc17 §6.7 的豁免/决策记录不完整 |
| **对外表述建议** | "Phase 4 RaftNode 拆分完成；Linux 全量 CI 通过；Windows 功能面无回归（1 个既有墙钟 flake 已登记）；T09/T14 正确性增强与部分测试门禁作为 Phase 5 前置" | **不要**写"所有已知风险清零 / 生产级" |

### 8.2 转无条件 GO 的 must-fix（按优先级）

**P1（必须，否则只能维持 Conditional）**
1. **T09 正确性收口**：R-SNAP-10（`TakeSnapshot` 与 `apply_mutex_` 串行/apply_guard）、
   R-INV-06（no-op/Propose WAL 失败 `log_.TruncateFrom` 回滚）、R-INV-09（`MajorityIndexLocked`
   self 进度用 `persisted_index_` 或 min(LastIndex,persisted)）+ 对应 T-04/T-05/T-15 定向测试；
   或由 lead 在 doc17 §6.7/doc20 §6 正式登记"Phase 5 前置 + 不阻塞 Phase 4 结构交付"并给出目标批次。
2. **T14/R5 决策**：实现 lease 参数校验、ReadIndex `reply.term==term` 多数派确认、R-INV-11..15；
   或正式登记"未做，S5d 验收不覆盖 lease/ReadIndex 安全性"并给出 Phase 5 任务。
3. **测试门禁补齐**：`ci.sh TARGETS` 增 `log_recovery_test`、`s4_lifecycle_regression_test`；
   新增 `replica_facade_test`（61 API smoke/幂等）；补 T-LK-02/03/04/05 或逐条书面豁免；
   T17 之后重跑一次完整 `ci.sh`（并复跑 `replication_concurrency` 等 flake 目标）达到稳定全绿。
4. **证据/回滚材料修复**：补 T07 证据（或正式声明由 t08/before + R3+T05T 重建）；
   补 `t12_s5c/before/` 四文件（R5c_before）；把 t08/t14/t16 归档 diff 重新生成（保留空上下文行）；
   在 doc20/document 21 中登记 CRLF→LF 归一化与 "build_key.log 有预存 warning" 的事实；
   更新 doc20 §7.1 的"各 4 文件"表述（R5c 实际缺失）。

**P2（强烈建议）**
5. **Windows 签字**：在 T18 报告基础上由 lead 决定接受该墙钟 flake 或改测试；如需 Windows 全 target，
   重新 configure 把 `s4_lifecycle_regression_test` 纳入并复跑。
6. **S6 收尾项**：补 `Raft() -> RaftNode *` 访问器（如仍有外部需求）、`/metrics` 前后名称集合 diff
   与工具实跑证据（Linux）、`ci.sh`/`check_layers.sh` 更新列入同一补丁并重跑。
7. **RaftNode 自包含性**：为 `RaftNode` 增加析构时 `StopRaft()`（或 deleted 构造 + 显式生命周期），
   消除 standalone 误用导致 `std::terminate` 的风险；把 `State()/NextIndex()/MatchIndex()/LastAck()/
   SetCommitIndex/SetLastApplied/SetClusterSize` 标注为"需持锁/仅装配/仅测试"并在 API 注释中固化。

**P3（清理/文档）**
8. 清理 `ReplicaServer::SendSnapshotToPeer/LoadSnapshotForSend` 死代码；清理仓库根 `test_logreplication.log`
   （136 KB，测试副作用，T18 §7 已登记）；修正 doc20 中"各 4 文件"、"0 warning"等不精确表述；
   在 doc16/17 中登记 T07/T09/T15 的编号/证据偏差。

### 8.3 残余风险登记（按严重度）

| ID | 级别 | 状态 | 风险 / 影响 | 证据 / 建议 |
|---|---|---|---|---|
| R-01 | **P1** | ❌ 开放 | **T09 未执行**：R-SNAP-10 `TakeSnapshot` 读 `last_applied` 后序列化，无 `apply_mutex_` 串行；非幂等状态机可能"快照标号落后于内容"（重放 WAL 尾部会导致状态不一致） | `snapshot_service.cpp:23-60`（TakeSnapshot 无 apply_guard）、`raft_node.cpp:387-426`（ApplyCommitted 有 apply_mutex）；doc20 §6 R-T09-01；Phase 5 前置 |
| R-02 | **P1** | ❌ 开放 | **R-INV-06**：no-op/Propose 的 `wal_writer_->Append` 失败只降级/返回失败，不回滚已 append 的 `log_` 条目；重启前后 LastIndex 可能不一致，单节点/自回包场景 commit 可越过 WAL 持久点 | `raft_node.cpp:1011-1023`（no-op 失败）、`1180-1192`（Propose 失败）；doc13 §3.4；建议 T09 同批 `LogStore::TruncateFrom` |
| R-03 | **P1** | ❌ 开放 | **R-INV-09**：`MajorityIndexLocked` 的 self 进度用 `log_.LastIndex()` 而非 `persisted_index_`；单节点/自身回包场景 commit 可能超过本地持久点 | `raft_node.cpp:496-501`；doc20 §6 R-T09-03；建议 Phase 5 修 + 单节点 fsync 测试 |
| R-04 | **P1** | ❌ 开放 | **T14/R5 未执行**：ReadIndex 回包只判 `term > 当前 term`，`term < term` 或 `success=false` 的回包仍计入 ack；`SetLeaseReadEnabled` 无 `L + drift + RTT < election_timeout` 校验；`max_clock_drift_ms_` 无读取点 | `raft_node.cpp:153-158`（setter）、`1300-1335`（ReadIndex ack）；doc20 §6 R-T14-01；建议实现或正式豁免 + Phase 5 任务 |
| R-05 | **P1** | ❌ 未满足 | **DoD 测试门禁缺口**：ci.sh 38 vs 40 测试文件；缺 facade test；T-LK-02/03/04/05 与 T-03/04/05/15、T-09/T-10 不存在 | §6.2；建议按 §8.2-3 补 |
| R-06 | P2 | 🟨 | **S6 计划项未做**：`Raft()` 访问器、`replica_facade_test`、`ci.sh`/`check_layers` 更新、`/metrics` 运行时 diff、工具实跑证据；仅静态指标名集合（41）一致 | §6.2-3；doc20 §4.2 以"工具构建 + drill"部分替代，但 S6-4 未闭环 |
| R-07 | P2 | 🟨 | **证据/回滚材料**：t07 无目录；t12 before 缺失；t08/t12/t14/t16 部分 diff 不可直接重放；S5d CRLF→LF 未登记；T13/t14/t16 verify 脚本硬编码 `%TEMP%`/WSL 路径 | §3.1/§3.4；建议补快照与重生成 diff；不阻塞代码结论，但违反 doc17 §6.5 |
| R-08 | P2 | 🟨 | **TSan/full CI 稳定性**：T16 full CI 4 次仅 1 次全绿；T17 修复了 `raft_p0` flake（80 次 TSan 0 警告），但**未重跑完整 ci.sh**；run3 的 `replication_concurrency` 选举超时未定向修复 | `t16_s6/run_attempts.md`、`TSAN_FLAKE_ANALYSIS.md`、`t17_tsan_flake/`；建议 T17 后 full CI |
| R-09 | P2 | 🟨 | **Windows**：功能 177/0/4 与基线一致，但 `TcpAsyncBatchingBeatsSync` 墙钟软断言 3 轮 1 次/隔离 10 次 1 次 flake；34 个 POSIX-only 用例编译期排除、4 skip；无 Windows TSan；`s4_lifecycle` 未在 Windows 构建（未 reconfigure） | `t18_windows_post_s6/REPORT.md`；建议接受 flake 或改测试；如需 Windows 全 target，reconfigure |
| R-10 | P2 | 🟨 | **RaftNode 生命周期/API 隐患**：RaftNode 无析构 StopRaft（standalone 误用 terminate）；`State()/NextIndex()/...` 无锁 API 可被误用；15 个 deps 钩子使 RaftNode 仍非完全自包含（依赖 Facade 的 lifecycle_latch_/thread-local） | §2.5/§2.6；建议加析构/API 契约注释 |
| R-11 | P3 | 🟨 | **死代码/仓库卫生**：`ReplicaServer::SendSnapshotToPeer/LoadSnapshotForSend` 0 调用者；仓库根 `test_logreplication.log` 136 KB 测试残留 | §4.2；建议清理/归档 |
| R-12 | P3 | 🟨 | **文档精度**：doc20 §7.1 称 R5c_before"各 4 文件"（实际 `t12_s5c/before/` 不存在）；S6 SUMMARY "0 warning/error" 与 `build_key.log` 6 条预存 warning 不符；T07 证据缺口未披露 | §3.1/§3.4；本报告已登记，建议 doc20 增补 |

### 8.4 不建议的表述

- ❌ "Phase 4 全部完成 / 无遗留风险 / 生产级"——T09/R5、测试门禁、回滚材料与 Windows 全 target 均未闭环。
- ✅ "Phase 4 RaftNode S4/S5/S6 拆分完成：单状态/单锁/61 API/wire/disk/CMake 均达标；Linux 全量 CI
  通过；Windows 功能无回归（1 个既有墙钟 flake 已登记）；T09/R5 等列为 Phase 5 前置。"

---

## 9. 附录 A：只读复现命令（节选）

```bash
# 1) 最终树哈希（应等于 t16_s6/after.sha256）
sha256sum src/include/replication/raft_node.h src/replication/raft_node.cpp \
          src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp

# 2) S6 静态验收（27/27 PASS）
python3 artifacts/ci/t16_s6/verify_s6.py . artifacts/ci/t16_s6/before

# 3) 单状态/单锁/残留反证（期望 0 命中）
grep -rn "RaftCore\|raft_core_\|MutableCore" src/ test/ tools/
grep -n "RaftState raft_state_\|std::mutex latch_;\|LogStore log_" src/include/replication/tcp_transport.h
grep -n "friend class ReplicaServer" src/include/replication/raft_node.h
# 锁/线程归属
grep -n "raft_thread_" src/include/replication/*.h src/replication/*.cpp
grep -n "std::mutex" src/include/replication/raft_node.h src/include/replication/tcp_transport.h

# 4) coverage 独立复算（用 lcov info 直接数 DA/FNF/FNH）
python3 - <<'PY'
# 解析 artifacts/ci/t16_s6/logs/tmp_full/ci_cov_repl.info
PY

# 5) wire 函数不变（与 S4a 树逐 token）
# 本审计脚本思路：提取 tcp_transport.cpp 的 Encode*/Decode*/FillAppendEntries，
# 去注释/空白后比较 S4a 树与最终树；实测 39/39 identical。

# 6) Windows 结果复核
cat artifacts/ci/t18_windows_post_s6/summary.json
grep -E "R[123]|181|177|176" artifacts/ci/t18_windows_post_s6/REPORT.md | head
```

## 10. 附录 B：证据索引（本审计实际读取/复算）

| 类别 | 路径 | 用途 |
|---|---|---|
| 最终树哈希 | `artifacts/ci/t16_s6/after.sha256`、`before.sha256`、`final.diff` | 最终状态、S6 diff |
| S6 静态验收 | `artifacts/ci/t16_s6/verify_s6.py` + `logs/verify_s6.log` | 27 项复跑 |
| S6 全量 CI | `logs/ci_full_run4.log`、`logs/tmp_full/`（164 stage 日志）、`logs/tmp_full/ci_cov_repl.info` | CI/coverage 复算 |
| S6 flake | `TSAN_FLAKE_ANALYSIS.md`、`logs/run_attempts.md`、`logs/tsan_flake/`、`logs/tsan_interleaved/` | 3 次失败归因 |
| S6 codegen A/B | `logs/codegen_ab/*.o`、`before_text.bin/after_text.bin`、`before_raft_node.o/after_raft_node.o` | 本审计用 `readelf` 复算 |
| 逐步证据 | `artifacts/ci/t08_s4b/`、`t10_s5a/`、`t11_s5b/`、`t12_s5c/`、`t13_s5d/`、`t14_s5e/` | before/after、tokens、日志 |
| S4a 重建基准 | `artifacts/rollback/R3_after_20261127/files/` + `artifacts/rollback/patches/T05T_on_R3_after.diff` | 重建 S4a before |
| S4 前基线 | `artifacts/ci/t02w_post_t06/`、`t06_linux_ci/`、`fix-t05t/` | Windows/Linux 基线、T05T |
| T17 修复 | `artifacts/ci/t17_tsan_flake/`（README/final.diff/before/after/logs） | flake 修复证据 |
| T18 Windows | `artifacts/ci/t18_windows_post_s6/`（REPORT.md/summary.json/tests/run1-3/logs） | Windows 最终复验 |
| 文档 | `docs/整合/17/18/19/20` | DoD/前序结论/完成报告对账 |

## 11. 附录 C：审计发现 → 建议任务映射

| # | 发现 | 建议任务 / owner |
|---|---|---|
| 1 | T09/R-SNAP-10/R-INV-06/09 开放 | Phase 5 前置任务（`s5-prereq-fixer` 原 T09 卡）+ T-04/T-05/T-15 测试 |
| 2 | T14/R5 未执行 | lead 决策：实现或书面豁免 + Phase 5 任务（`readindex-fixer`） |
| 3 | ci.sh target 缺 2 + facade test 缺 | `ci`/`t16-facade` 补测；新增 `replica_facade_test` |
| 4 | T-LK-02/03/04/05、T-03/04/05/15、T-09/T-10 缺 | 随对应功能任务补测，或正式豁免登记 |
| 5 | T07 证据缺口、R5c_before 缺失、diff 不可重放 | `baseline-keeper` 补快照/重生成 patch（`artifacts/rollback/patches/R4a…R6` + MANIFEST） |
| 6 | T17 后未重跑 full CI | `ci-runner` 重跑 full（含 TSan/ASan/UBSan/coverage）并归档 |
| 7 | Windows 墙钟 flake / s4_lifecycle 未入 Windows | `t18-windows-post-s6` 收尾建议 + lead 决策；如需全 target 则 reconfigure 重跑 |
| 8 | RaftNode 无析构 StopRaft / 无锁访问器 | Phase 5 `RaftNode` API 收口小任务 |
| 9 | 死代码 / 根日志残留 | Phase 4 清理小任务（低风险） |
| 10 | doc20 表述精度（R5c、0 warning、T07） | `t19-docs` 追加更正文 |

---

> **审计员结论（一句话）**：**S4/S5/S6 的结构迁移是干净且可验证的——最终树与 R6_after 逐字节一致，
> 单状态/单锁/61 API/wire/disk/CMake 硬约束全部成立；但按 doc17 §6 的全量 DoD，Phase 4 仍
> NO-GO（T09/T14、测试门禁、S6 收尾项、回滚证据与 Windows 全 target 未闭环），应表述为
> "拆分完成 + Linux 全量验证通过"，并把 T09/R5 作为 Phase 5 前置条件。**
