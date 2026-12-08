# 18 Phase 4 当前状态终审（T03 / Gate-A）

> **文档编号**：18（接续 [14_Phase4已完模块审核.md](14_Phase4已完模块审核.md)、[15_Raft锁序与线程契约.md](15_Raft锁序与线程契约.md)、
> [16_Phase1-4修改文件清单.md](16_Phase1-4修改文件清单.md)、[17_Phase4后续执行计划.md](17_Phase4后续执行计划.md)）。
> **任务**：doc17 §3 **T03 final auditor A**（Gate-A；P0 门禁）。
> **角色**：`final-auditor`（**只读审计**：未修改 `src/` / `test/` / `scripts/` / `CMakeLists.txt` / `build/` / `build-linux`；
> 只写本文件与 `artifacts/ci/20261127_baseline/audit/**`）。
> **执行时间**：2026-11-27 09:29–09:52（Asia/Shanghai）。
> **基线**：2026-11-27 00:48 工作区（`tcp_transport.h` SHA256 `3c792210…`、`tcp_transport.cpp` `9f664909…`，
> 与 doc17 §0.1 / doc16 §1.3 / T02 报告 §0 完全一致）。
> **平台**：Windows 本机（Git Bash 文件层）+ T02 的 WSL 证据（本审计**未重新跑** CI，只做证据链复核与独立复算）。

---

## 0.0 Phase 4 最终状态回填（2026-11-27 20:40）

> 本文写于 Phase 4 执行前（2026-11-27 09:29–09:52），正文的"现状 / 未完成 / NO-GO"均为**当时快照**，不再是当前状态。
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

> **对本文的直接影响**：本文的 **Gate-A（T03）= PASS / GO** 仍是有效结论；其 **"S4 = NO-GO"**
> 已被 doc19 的条件性 GO + `S4-B0-1（T05T）` / `S4-B0-2（BL）` 闭环取代：G0/T02-Windows 由
> `t02w_post_t06` 补绿（177 pass / 4 skip / 0 fail，39 exe），T05T 落库测试与 `shutdown_done_` 原子化，
> R3_after（227 文件）+ `patches/` 固化。随后 S4a/S4b、S5a–S5e、S6 全部执行，最终树 19:51 全量 CI 14/14 PASS。
> 本文 §11.2 的"S4 NO-GO"与 §7.4 的 doc15 过期点均以 doc20 为准。

## 0. 结论摘要（先看 10 条）

1. **T03 Gate-A 判定：PASS（GO）**。00:47–00:48 的 6 处未审计改动全部落在 doc14 B1/B7、doc15
   C15-5/C15-7 的允许范围内；**未发现 P0**（无死锁、无 UAF、无提交点回退、无锁序反向边）。
2. **改动集与实现精确复现**：R0（00:21）→ 当前 4 个文件的行为变化只有 4 处（`install_base` 单调 `max()`、
   v2 安装加 `apply_latch_`、`ApplyCommitted` 加 `apply_mutex_`、`SetMetrics` 锁外注册），
   `snapshot_service.{h,cpp}` 纯注释（+8/−0）。`git diff --no-index --numstat` 为 `42/5、44/7、8/0、8/0`，
   与 doc16 §1.3 **逐项对账一致**；没有第 5 处计划外行为变化。
3. **`apply_mutex_` 锁序实现正确**：顺序为 `apply_latch_ → apply_mutex_ → latch_ → StateMachineHost::latch_`，
   与 doc15 C15-5-2 的原文规定逐字一致；3 个 `ApplyCommitted` 调用点（raft 线程 / Propose 线程 / worker `Apply`）
   **都不持 `latch_`**，`apply_latch_` 的 3 个获取点都在函数入口、无 `latch_` 内获取 → 不存在
   `latch_ → apply_mutex_` / `latch_ → apply_latch_` 反向边。
4. **`install_base` 的 `max()` 是安全的正向收口**：在"入口前置检查 + 调用方持 `apply_latch_`"下，`index > log_.LastIndex() ≥ persisted_index_`
   恒成立，`max()` 在当前不变量下是防御性 no-op，**不会**把 `persisted_index_` 抬到 WAL 未持久的位置。
   真正的剩余缺陷是 **R-SNAP-03（`wal_writer_->ResetAtBase` 返回值仍被忽略）**，已映射 T04。
5. **T01 R0b 回滚基线核验通过**：`sha256sum -c SHA256SUMS` → **226 OK / 0 FAILED**；226 个文件与当前工作区
   **逐字节一致**（workspace drift = 0）；恢复 dry-run 226 OK、13/13 目录无差异；覆盖 doc16 §9.2–§9.4 的
   **17 个新增代码/测试 + 8 个被修改 + 4 篇文档**；18 个 `CMakeLists.txt` guard 未变；R0 的 11 文件 = 7 同 + 4 变（与 doc16 §9.5 一致）。
6. **T02 Linux 侧 CI 证据核验通过（独立复算）**：6 次全量 = 4 PASS / 2 阶段 flake；归档的 5 次 × 4 构建 × 38 target
   = **760 个二进制运行、每次 209 个 gtest 用例、0 失败**；TSan/ASan/UBSan/Valgrind 独立 grep **0 命中**；
   coverage 从 `ci_cov_repl.info` 复算 **4021–4023 / 5040 = 79.8%**、函数 349/377；backup ×10 = 10/10；
   `log_recovery_test` 手工 PASS。→ **条件性 PASS（Linux 侧）**。
7. **T02 Windows 侧 OPEN（P0 阻塞）**：`build/.ninja_log` 仍为 **2026-11-26 22:55:43**；Windows 632 文件 SHA 未变；
   `windows_summary.md` 明确 "STATUS: NOT RUN"。G0 的 "Windows 全量构建 + 可运行 target 全绿" 未满足，
   因此 **S4 入口的 G0 未闭合**。
8. **源码在审计期间完全未变**：审计开始/结束 14 个核心文件 SHA256 一致；且与 R0b（08:52）、
   T02 同步基线（08:54 的 632 文件）三方互证完全一致；`find src test scripts tools -newermt "2026-11-27 08:52:46"`
   为空 → T01/T02/T03 三个任务都没有"顺手改源码"。
9. **发现的问题（均非新 P0）**：① R-SNAP-01 / R-INV-08 / SetMetrics 三处修复**没有任何定向测试**
   （T-LK-01 / T-LK-04 / T-04 / T-05 仍缺，属"代码修复但行为未验证"）；② **doc15 在 00:47 后已过期**
   （仍写 "`apply_mutex_` 不存在"、`apply_latch_` 2 处（实为 3 处）、§3.1 矩阵缺新边）；③ v2 安装每块持
   `apply_latch_` 且每块 `adopt_leader` 落盘，会放大 follower ACK 延迟（R-SNAP-02，T04 修）；
   ④ R-SNAP-03/04/07/10、R-INV-09、B4 残留、B6 生命周期仍开放；⑤ doc17 §0.1 的 "79 行 `latch_`" 无法复现（实测 83/101 口径见 §8.3）。
10. **最终门禁判定**：
    - **Gate-A（T03）= PASS / GO**：8 问全部有结论，遗留 P0 为空；00:47 修复**已审计、可作为 S4 起点**（doc17 §6.7 的
      "不得带着未审计修复进 S4" 条款已满足）。
    - **S4 RaftCore 入口 = NO-GO（当前）**：阻塞为 **T02-Windows（G0）** 与 **T04 → T05 → T06** 串行链未完成
      （doc17 §4.1 主链）；00:47 修复的定向验证建议并入 T05/T09。**不是**因为 00:47 改动有错。

### 0.1 T03 验收自检（对照 doc17 §3 T03 任务卡）

| 验收项（doc17 T03） | 结果 | 证据 |
|---|---|---|
| `docs/整合/18_Phase4终审.md` 存在 | ✅ | 本文件 |
| 8 个审核问题逐条有 `file:line` / 命令证据 | ✅ | §2 Q1–Q8 |
| 明确 GO / 条件性 GO / NO-GO | ✅ | §11（Gate-A = GO；S4 = NO-GO） |
| 发现的 P0 已映射到任务 | ✅（本审计未发现代码 P0；流程 P0 已映射） | §9、§11.2 |
| 审核前后 12+ 核心源码 SHA256 一致 | ✅ | §1.4、附录 A（14 文件一致） |
| 含"证据缺口"与"假绿"清单 | ✅ | §5.4 |
| `lint_docs.sh` 通过 | ✅ | 审计前 55 文件 PASS；落盘后 56 文件 PASS（§13.2） |
| 只读（未写源码/CMake/build，写范围合规） | ✅ | §1.1、§1.4 |

---

## 1. 审计范围、方法与不变量

### 1.1 角色与写边界

- **只读对象**：`src/replication/tcp_transport.cpp`、`src/include/replication/tcp_transport.h`、
  `src/replication/snapshot_service.cpp`、`src/include/replication/snapshot_service.h`（00:47 改动 4 文件），
  以及 `snapshot_service` 消费方、`raft_node.*`、`raft_state.h`、13 个 `SnapshotContext` 回调、`MetricsRegistry`。
- **写范围（T03 任务卡允许）**：`docs/整合/18_Phase4终审.md`（新）、`artifacts/ci/20261127_baseline/audit/**`。
  未创建 `artifacts/rollback/**`（T01 产物只读）、未改 `scripts/linux/ci.sh`、未跑构建。
- **审计对象不是"当前代码是否完美"**，而是三个问题：① 00:47 未审计改动的正确性/越界性；
  ② T01/T02 证据是否真实、充分、可复现；③ 现在能不能进 S4 `RaftCore`（T07）。

### 1.2 基线事实（本次实测，全部可复现）

| 对象 | 实测值 | 与上游文档一致性 |
|---|---|---|
| `src/include/replication/tcp_transport.h` | 687 行 / 29339 B / SHA `3c792210…` | doc17 §0.1 / doc16 §1.3 / T02 §0 一致 |
| `src/replication/tcp_transport.cpp` | 3460 行 / 129544 B / SHA `9f664909…` | 同上 |
| `src/include/replication/snapshot_service.h` | 110 行 / 4136 B / SHA `69b7ddc0…` | 同上 |
| `src/replication/snapshot_service.cpp` | 354 行 / 13636 B / SHA `d87b827b…` | 同上 |
| `src/include/replication/raft_node.h` | 165 行 / SHA `fa87a9a2…`（S2 骨架，`raft_core_` 全仓 0 引用） | doc17 §1.1-S2b 一致 |
| `src/replication/raft_node.cpp` | 119 行 / SHA `7945c254…` | 同上 |
| 锁统计 | `std::scoped_lock` **95** 行；`lock(latch_)` **69** 处；`apply_latch_` 获取点 **3** 处；`apply_mutex_` 获取点 **1** 处 | doc17 §0.1 的 95/79 中 95 一致，79 见 §8.3 |
| 测试 | `test/recovery/*.cpp` 32 + `test/replica/*.cpp` 7 = **39**；`ci.sh` `TARGETS` = **38**（缺 `log_recovery_test`） | doc17 §0.1 一致 |
| 版本控制 | 非 git 仓库；回滚靠 `artifacts/rollback/R0*` + SHA256 + patch | doc17 §0.1 一致 |
| 回滚基线 | `R0b_20261127`：226 文件 / 2384238 B / 13 目录 | T01 MANIFEST 一致（本审计已独立复验，见 §4） |
| CI 基线 | 6 次全量（08:49–09:25），4 PASS / 2 阶段 flake | T02 `summary.md` 一致（本审计已独立复算，见 §5） |

### 1.3 审计方法（证据驱动）

1. **精确 diff 重建**：R0（00:21，改前快照）vs 当前，使用 `git diff --no-index`（本机 bundled `diff` 是 WinuxCmd
   1.2.1 的移植版，对 CRLF 有重复上下文行的渲染 bug，**不采用**；本审计 patch 全部用 git 生成并存入
   `artifacts/ci/20261127_baseline/audit/gitdiff_R0_*.patch`）。
2. **静态锁审计**：对 `apply_latch_` / `apply_mutex_` / `latch_` / `snapshot_stage_latch_` / `take_latch_` /
   `log_append_latch_` 的每处获取点做"函数入口 → 最外层锁 → 内层锁"的调用链检查；对 `ApplyCommitted` 的 3 个调用点
   检查当时的持锁集合；对 `MetricsRegistry::Render` 的 gauge 惰性求值链检查 ABBA 边。
3. **证据链独立复算**：不采信 T02 报告数字，直接对 `runs/run*/tmp_logs/`、`ci_cov_repl.info`、
   `sync/sha_win.txt`、`tsan_warnings.txt` 重算（脚本与输出见附录 B/C）。
4. **哈希不变量**：审计开始/结束各算 14 个核心文件 SHA256（附录 A），并分别与 R0b、T02 同步基线比对。
5. **文档对账**：doc14 B1–B10、doc15 C15/LK15、doc16 §1.3/§9、doc17 §1/§3/§5/§6.7，逐条以代码为准。

### 1.4 源码哈希不变量（审核前后一致）

- `artifacts/ci/20261127_baseline/audit/source_sha256_audit_start.txt`（09:31）
- `artifacts/ci/20261127_baseline/audit/source_sha256_audit_end.txt`（09:46）
- `diff` 结果：**`SOURCE_HASH_UNCHANGED=YES`**（14/14 文件逐字节一致）。
- 交叉证据：R0b FILELIST 226/226 = 当前工作区；T02 `sync/sha_win.txt` 632/632 = 当前工作区
  （`audit_checks.log` 第 1、2 节）。→ **T03 期间没有任何人改源码**。

---

## 2. 八问逐条裁决

### Q1 未审计改动的越界性：6 处改动是否都在 doc14/doc15 允许范围内？有无计划外行为变化？

**结论：全部在允许范围内；行为变化恰好 4 处（与 doc16 §1.3 一致），无计划外第 5 处；3 个副作用已登记。**

| # | 改动 | 位置（当前代码） | 计划依据 | 行为变化 | 裁决 |
|---|---|---|---|---|---|
| 1 | `install_base` 四个下标改 `std::max` 单调化 | `tcp_transport.cpp:1179-1196` | doc14 B7 修法；doc15 C15-5-3 原文"`install_base` 改 `max()`" | 是（防御性；当前不变量下 no-op，见 §3.3） | PASS |
| 2 | `InstallSnapshotChunk` 加 `apply_latch_` | `tcp_transport.cpp:1555-1568` | doc14 B7 R-SNAP-01；doc15 LK15-07/C15-5-3 | 是（v2 安装与 AE 串行；副作用：每块阻塞 AE，见 §3.2） | PASS |
| 3 | `ApplyCommitted` 加 `apply_mutex_` | `tcp_transport.cpp:1455-1468`、`tcp_transport.h:441` | doc14 B7 R-INV-08；doc15 LK15-08/C15-5-2 | 是（applier 串行；副作用：host apply 慢时 ACK 延迟，见 §3.4） | PASS |
| 4 | `SetMetrics` peer 段锁外注册 | `tcp_transport.cpp:1628-1723` | doc14 B1 / doc15 LK15-01 原文"锁外注册" | 是（消除 ABBA；指标面/顺序不变，见 §3.5） | PASS |
| 5 | `snapshot_service.{h,cpp}` 注释 | `snapshot_service.h:69-76`、`snapshot_service.cpp:237-240/305-308` | doc15 C15-7 / R-SNAP-01 契约 | 否（`+8/−0` 纯注释） | PASS |
| 6 | `tcp_transport.h` 注释 + 新成员 `apply_mutex_` | `tcp_transport.h:287-297/387-394/418-441` | doc15 C15-5-2 / B6 锁契约 | 否（注释）；成员本身是 #3 的载体 | PASS |

- **计划外行为变化：无**。`git diff --no-index --numstat` 与 doc16 §1.3 完全一致（`42/5`、`44/7`、`8/0`、`8/0`），
  说明"改动集"被完整重建，没有未在 doc16 登记的 hunk。
- **但不是"零副作用"**（见 §3.2/§3.4）：v2 安装现在每块持 `apply_latch_`；`ApplyCommitted` 现在跨 applier 串行。
  这两个都是**设计意图内的代价**，但需要在 T-04/T-LK-04 里量化（doc17 T09/T05）。
- **一个语义澄清**：`install_base` 的 4 个 `max()` 在当前不变量下全部是**恒等 no-op**（证明见 §3.3），
  它们不是"修好了越界写回"，而是"即使不变量被破坏也不回退"的兜底；真正的修复是 #2 的 `apply_latch_`。

### Q2 P0 覆盖与残留：9/9 higher-term 路径是否仍全部走 `StepDownLocked`？`on_higher_term`/`adopt_leader`/v1 缺口现状？

**结论：9/9 仍全部走 `StepDownLocked`（且有 `assert(term > current)`）；B4 两个残留仍开放（T04）；v1 无 term 的协议缺口仅 legacy 路径可达。**

- `StepDownLocked` 定义：`tcp_transport.cpp:2439-2445`，首行 `assert(term > raft_state_.CurrentTerm())`（:2440），
  内部 `raft_state_.StepDown` → `BecomeFollowerLocked` → `PersistHardStateLocked`（返回 bool）。
- 9 个可观测 higher-term 入口（与 doc14 §3.1 逐条对应，行号为当前代码）：
  1. `Vote`（更高 term RequestVote）：`tcp_transport.cpp:2472`
  2. `Apply`（更高 term AppendEntries）：`:2587`
  3. `ReplicateOnce`（AE 回复更高 term）：`:2144`
  4. `Query`（ReadIndex 心跳回复更高 term）：`:2343`
  5. `StartElection` 阶段 1（PreVote 回复更高 term）：`:1952`
  6. `StartElection` 阶段 2（正式投票回复更高 term）：`:2019`
  7. `on_higher_term` 回调（快照块回复更高 term）：`:1149`（调用点 `snapshot_service.cpp:188-192`）
  8. `adopt_leader` 回调（分块安装收到更高 term）：`:1167`（调用点 `snapshot_service.cpp:246`）
  9. 客户端 `Query` 携带更高 term：`:2290`（doc13 表外第 9 条）
  → 9/9 命中；`grep -n "StepDownLocked"` 共 9 个调用点（不含定义/声明），无遗漏。
- **残留 A（B4-1 / R-SNAP-02，P1）**：`on_higher_term` 仍是 `std::function<void(int)>`（`snapshot_service.h:32`），
  `(void)StepDownLocked(...)`（`:1149`）**吞掉落盘失败** → 快照发送路径可能"以为已降级实际未持久化"。映射 **T04-C4**。
- **残留 B（R-SNAP-02 的第二半，P2）**：`InstallChunk` 在 `adopt_leader` 失败时直接 `return reply;`
  （`snapshot_service.cpp:246-248`），而 `reply.term` 在 `:249` 才赋值 → 失败回包 `term=0`，leader 无法据此降级。
  映射 **T04-C1/C5**。
- **v1 `InstallSnapshot` 无 term（D4 记录项）**：`SnapshotRequest`（`raft_messages.h`）无 term 字段，
  handler 在 `tcp_transport.cpp:2773-2784`；**生产发送方只走 v2**（`snapshot_service.cpp:182` 调
  `InstallSnapshotChunk`），v1 仅 `in_memory_raft_transport.h` 测试/历史路径可达 → **仍只影响 legacy 路径**，
  按 D4 本阶段只记录、不改 wire。裁决：与 doc17 §1.2-R13/D4 一致，**非 P0**。

### Q3 单一真相：S1/S3 的 grep 证据是否仍成立？`current_term_committed_` 7 条降级路径是否已并入？写点是否都在 `latch_` 内？

**结论：成立（结构证据 + TSan 0）；R-INV-04 实现闭环；`current_term_committed_` 仍是独立 bool（S4a 要并入 `RaftCore`）。**

- 旧字段残留检查（doc14 §4.1 原命令）：
  `grep -nE '\b(current_term_|voted_for_|leader_id_|role_)\b' tcp_transport.cpp tcp_transport.h` → **无输出（rc=1）**。
- `raft_state_` 87 行出现（与 doc17 §0.1 一致）；写入仍只经 `SetRole/SetCurrentTerm/SetVotedFor/SetLeaderId/StepDown`
  （doc14 §4.1 列出的 23 处写点），`SnapshotHardState()` 只在 `PersistHardStateLocked` 使用。
- `current_term_committed_` 写点仅 4 处，全部在 `latch_` 内：
  `AdvanceCommitLocked`（`:1850`，由 `ReplicateOnce` 的 `latch_` 区间调用）、
  `StartElection` 选举失败清位（`:1985`）、leader no-op 清位（`:2052`）、
  `BecomeFollowerLocked`（`:2434`，所有调用方持 `latch_`）。
- 7 条同 term 降级路径已统一到 `BecomeFollowerLocked`（doc14 §3.5 的 7 条 → 当前调用点
  `:1878/:1955/:1966/:1992/:2033/:2080/:2595`，共 7 处 + `adopt_leader` 同 term 分支 `:1172`）。
- getter 角色保护：`CurrentTermCommitted()`（`:1537-1542`）返回 `role == LEADER && current_term_committed_`；
  `LeaseValid()`（`:1789-1793`）同样有 `role == LEADER` 前置。
- **残余（非 P0，T07 收口）**：`current_term_committed_` 仍是 `ReplicaServer` 的独立 bool
  （`tcp_transport.h:531`），不是 `RaftState` 的派生状态；doc17 T07 已把"搬进 `RaftCore`"列为 S4a 动作。
  TSan 0 只覆盖已执行路径，**不能证明**未执行分支的写点——但本次 grep 已逐点核对持锁。

### Q4 S2 接线与 clamp：纯函数接线后的行为变化是否记录/接受？`raft_node.h:84-86` 注释是否要随 S4 修正？

**结论：clamp 已接线且按 D1 接受；`ResetElectionDeadline` 非法配置钳制已生效；RNG 流不等价属已记录项；`raft_node.h` 注释公式错误仅注释问题（代码正确），T16/S4 修正。**

- `AdvanceCommitLocked`（`tcp_transport.cpp:1841-1852`）转发 `RaftNode::AdvanceCommitIndex`；
  clamp 在纯函数 `raft_node.cpp:86-101`：`const int scan_from = std::min(candidate, log.LastIndex())`（:91）——
  follower 回包 match 虚高时不再越界读日志（R-INV-07 的防御）；`progress.commit_index` 与 `current_term_committed`
  一起由返回值覆盖（:1848-1850），避免只更新一个。
- `ResetElectionDeadlineLocked`（`tcp_transport.cpp:1828-1832`）转发
  `RaftNode::ResetElectionDeadline`（`raft_node.cpp:104-118`）：`std::max(1, election_timeout_ms)` +
  `std::max(0, node_id) * 47` 偏置 + 线程局部 RNG → 非法配置被钳制。
- **行为变化记录状态**：D1（保持 clamp）已在 doc15 §9.3-4 与 doc17 §7 记录；doc12/13 的"行为变化"回填仍待 **T16**。
- `raft_node.h:82-90` 注释"有 `n - n/2 = ceil(n/2)` 个节点 >= 它"对偶数 n 是错的（n=4 时实际 3 个）；
  **实现正确**：降序第 `n/2` 个（0-based）左侧的元素个数 = `n/2 + 1` = 多数派（奇数/偶数均成立）。
  → doc14 B10-① 定级 P3 正确；**只需改注释，不改代码**，随 **T16/S6-1** 修正。
- RNG 流不逐位等价（B10-⑤）已登记为记录项，不影响 Raft 语义。

### Q5 锁/线程/快照风险：`apply_mutex_` 的合法边是否有反向路径？`install_base` 的 `max()` 是否抬高了 `persisted_index_`？

**结论：`apply_mutex_` 的 4 条合法边均无反向路径（详见 §7.3）；`install_base.max()` 在任何可达路径上都不会抬高 `persisted_index_`（证明见 §3.3）；v2 安装新增的 `apply_latch_ → snapshot_stage_latch_` 边是 C15-5-3 明确规定的，无环；残余风险是 R-SNAP-03（`ResetAtBase` 失败被忽略）→ T04。**

- 合法边（本审计复核的 4 条，与 doc15 C15-5-2/C15-5-3 对账）：见 §7.3 表格。
- 反向边核验：`latch_ → apply_mutex_` ❌ 不存在；`apply_mutex_ → apply_latch_` ❌ 不存在；
  `apply_mutex_ → take/stage` ❌ 不存在；`latch_ → apply_latch_`（F1）❌ 不存在（`apply_latch_` 3 个获取点全在函数入口）。
- `install_base`：`persisted_index_` 语义与四条写入点逐条核对 + 入口前置检查 + `apply_latch_` 串行化 ⇒
  `max()` 恒等于 `index`（NO-OP），无"抬高到未持久位置"；**真正的风险是** `wal_writer_->ResetAtBase(...)` 返回值被忽略
  （`tcp_transport.cpp:1193`，R-SNAP-03）：若 WAL reset 失败，`log_.ResetToBase`/四个下标已在内存推进 → 内存领先磁盘；
  这是**既有缺陷、非 00:47 引入**，但 `max()` 会让"失败后仍前进"更隐蔽，T04-C2 必须同时补失败回滚 + `persist_errors_++`。
- LK15-01..16 状态更新见 §7.2；TSan 0 是"已观测路径无倒序"的证据，**不能替代** T-LK-01/04/05 的定向并发用例。

### Q6 测试与证据是否充分：39 文件 / 38 target；6 个新 P0 用例是否真跑过；TSan 是否覆盖 12 target；Windows 红测是否登记？

**结论：Linux 侧充分（38 自动 + 1 手工；6 个 P0 用例在 5×4 组合中全部 PASSED；TSan 38 target ⊇ 12 target 基线；0 警告）；Windows 侧完全未跑 → 不能作为验收。**

- 39 个测试文件：`ci.sh` `TARGETS` 38 个全部在 CI 阶段被执行（每阶段 209 用例）；第 39 个 `log_recovery_test`
  未进 CI，但 T02 手工构建运行 `[  PASSED  ] 1 test`（`targeted/flake/log_recovery_test.log`）。
- 6 个新 P0 回归用例（`test/replica/raft_p0_regression_test.cpp:177/249/284/315/353/392`）：
  在归档的 `runs/run2..6/tmp_logs/ci_{base,asan,tsan,ubsan}_raft_p0_regression_test.log` 中均为
  `[==========] 6 tests ... [  PASSED  ] 6 tests.`（5 次 × 4 构建 = 20 个二进制运行）。
  即 **23:40 扩写的 6 个 P0 用例确实跑过**，不是"只编译"。
- TSan 覆盖：`ci.sh` 的 `TARGETS` 38 个包含 doc15 §8.2 的 12 target 基线（`multi_node/election/replication_protocol/
  symmetric_raft/snapshot_state/chunked_snapshot/durability/linearizability/dst/replication_concurrency/tcp_robustness/metrics`）
  → **超集覆盖**；每次全量 TSan 阶段 `cmake --build build-tsan` 后跑全部 38 target（`ci.sh` 的 TSan 阶段），
  归档 5 次 × 38 日志 + 单独 ×3 批次，独立 grep `WARNING: ThreadSanitizer` **0 命中**。
- Windows：**未执行**（`windows_summary.md` "STATUS: NOT RUN"）；`build/.ninja_log` mtime 仍 22:55:43；
  B9（`chunked_snapshot_test` 4/5 红）与 POSIX-only skip 清单**没有在本次 CI 里重新登记**
  → Windows "全绿"不可作为 S4 验收口径，必须由 **T02-Windows** 补证 + **T17** 关闭 B9。

### Q7 B1–B10 状态表是否与代码一致？doc17 声明是否有不符？

**结论：doc17 §1.1/§1.2 与代码基本一致（逐条见 §6）；发现 2 处需要回填的过期声明（B8 已可升级、doc15 全篇过期），详见 §6.3 / §8.3。**

### Q8 S4 门禁判定

**结论：Gate-A = PASS / GO；S4 `RaftCore` 入口 = NO-GO（当前）。** 阻塞清单与 "条件性 GO 触发条件" 见 §11。

---

## 3. 00:47–00:48 改动逐项审计（Q1/Q5 的细化）

### 3.1 精确 diff 与变更归类

| 文件 | numstat（git） | 内容 | 行为变化 |
|---|---|---|---|
| `src/include/replication/tcp_transport.h` | `+42/−5` | 3 段锁序/契约注释 + 新增成员 `std::mutex apply_mutex_`（:441） | 成员是 #3 的载体 |
| `src/replication/tcp_transport.cpp` | `+44/−7` | 4 个 hunk：`install_base` max；`ApplyCommitted` 加 `apply_mutex_`；`InstallSnapshotChunk` 加 `apply_latch_`；`SetMetrics` 锁外注册 | **4 处行为变化** |
| `src/include/replication/snapshot_service.h` | `+8/−0` | `InstallChunk` 的 R-SNAP-01 调用方契约注释（:69-76） | 无 |
| `src/replication/snapshot_service.cpp` | `+8/−0` | `InstallChunk` 两段临界区注释（:237-240 / :305-308） | 无 |

复现命令（存 `audit/gitdiff_R0_*.patch`）：

```bash
cd C:/Users/Administrator/Desktop/bustub-master
for f in src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp \
         src/include/replication/snapshot_service.h src/replication/snapshot_service.cpp; do
  git diff --no-index --no-color -- "artifacts/rollback/R0_20261127/$f" "$f"
done
```

> 说明：本机 `diff --version` 为 `WinuxCmd 1.2.1`，对 CRLF 文件会多渲染重复上下文行（R0 与当前都是 CRLF）；
> 本报告一律使用 `git diff --no-index` 的结果与 numstat，doc16 §1.3 的数字也是该工具口径，故可逐字节对账。

### 3.2 R-SNAP-01：v2 安装全程持 `apply_latch_`

- **实现**：`ReplicaServer::InstallSnapshotChunk`（`:1555`）在入口取 `std::scoped_lock apply_lock(apply_latch_)`（`:1566`）
  后调用 `SnapshotService::InstallChunk`（`:1567`）；v1 `InstallSnapshot`（`:1570`）原本就在 `:1571` 取同一把锁
  → v1/v2 互斥口径**一致**（R-SNAP-01 的原始诉求）。
- **为什么正确**：`InstallChunk` 内部在最后一块做 `SaveFromFile`（`snapshot_service.cpp:310`）→
  `RestoreFromFile`（`:315`）→ `install_base`（`:332-334`）→ `SetPosition`（`:335`），全部在调用方的
  `apply_latch_` 内；`apply_latch_` 同时串行 follower 的整条 `Apply()`（`:2572`），因此
  "恢复整份状态机"与"增量 apply 已 ACK 条目"不再交错，`install_base` 也不会与 AE 的 commit 推进竞争。
- **TOCTOU 关闭**：`InstallChunk` 入口的"快照是否比本地新"检查（`snapshot_service.cpp:250-255`）与
  收尾段在同一 `apply_latch_` 临界区（同一 RPC 调用内），`log_.LastIndex()` 在两者之间不会被 `Apply()` 改变。
- **无自锁**：`InstallChunk` 不再回调 `ReplicaServer` 公有方法（13 个回调直接改私有状态），不会重入 `apply_latch_`；
  v2 路径不会转调 v1 `InstallSnapshot`。
- **无环**：新增边 `apply_latch_ → snapshot_stage_latch_ → latch_/host/store/wal` 是 doc15 C15-5-3 明确规定的；
  `take_latch_`（TakeSnapshot）不取 `stage_latch_`，`stage_latch_` 不取 `take_latch_`（F6 仍不成立）。
  **注意**：doc15 §3.1 矩阵把 `apply_latch_ × take/stage/send` 标为 `✗`，与 C15-5-3 的"应当这样修"矛盾 → doc15 需回填（§7.4）。
- **副作用（非缺陷，登记）**：① 每个分块 RPC 都持 `apply_latch_` 做一次 stage 文件写（≤64 KiB）→ AE 被阻塞到写文件完成；
  ② 最后一块还包含 `SaveFromFile`（fsync/rename）+ `RestoreFromFile`，属"秒级"临界区；
  ③ `adopt_leader` 每块都调（`snapshot_service.cpp:246`），term==current 时 `BecomeFollowerLocked + PersistHardStateLocked`
  （fsync）在 `latch_` 内执行 → 每块一次 hard-state fsync 落在 `apply_latch_` 里（R-SNAP-02，T04-C1 修）。
- **残余（既有，未修）**：块间 AE 可以推进日志；若最后一块到达时快照已落后，走 `installed=true` 早退
  （`:250-255`），**staging 文件残留**且未清理（R-SNAP-05/06，§6.7 豁免/可选）。
- **裁决：PASS**（实现与 C15-5-3 一致、无死锁；性能影响映射 T04/T-LK-04；无新 P0）。

### 3.3 `install_base` 的 `std::max` 单调化（Q5 的"抬高"问题）

代码（`tcp_transport.cpp:1179-1196`）：

```text
context.install_base = [this](int index, int term) {
  { std::scoped_lock lock(latch_);
    log_.ResetToBase(index, term);
    commit_index_    = std::max(commit_index_, index);
    persisted_index_ = std::max(persisted_index_, index);
    last_applied_    = std::max(last_applied_, index);
    wal_base_index_  = std::max(wal_base_index_.load(), index); }
  if (wal_writer_ != nullptr) { wal_writer_->ResetAtBase(index, {}, nullptr); }  // 返回值仍被忽略
};
```

**不变量核对（逐写入点）**：

| 字段 | 其它写入点 | 不变量 | 结论 |
|---|---|---|---|
| `persisted_index_` | `:1393`（恢复，= base+tail）、`:1611`（v1 安装，= last_index）、`:2236`（Propose `max`）、`:2668`（AE 追加后 = LastIndex）、`:1188`（install_base `max`） | `persisted_index_ ≤ log_.LastIndex()` | 成立 |
| `commit_index_` | `:1587`（v1 安装）、`:1849`（`AdvanceCommitLocked`，候选 ≤ LastIndex）、`:2671`（AE `min(leader_commit, LastIndex)`）、`:1187`（install_base `max`） | `commit_index_ ≤ log_.LastIndex()` | 成立 |
| `last_applied_` | 仅 `ApplyCommitted`（`:1492`，`max(target)`，target=commit）；v1 安装 `:1613`；install_base `:1189` | `last_applied_ ≤ commit_index_` | 成立 |
| `wal_base_index_` | `:1400`（恢复，线程启动前）、`:1441`（GC，`≤ commit`）、`:1612`（v1）、`:1190`（install_base `max`） | `wal_base_index_ ≤ commit_index_` | 成立 |

**入口条件**：`SnapshotService::InstallChunk` 在 `request.last_index <= context_.last_log_index()` 时早退
（`snapshot_service.cpp:250-255`），只有 `index > log_.LastIndex()` 才会走到 `install_base`；
且调用方（`ReplicaServer::InstallSnapshotChunk`）持 `apply_latch_`，AE 不能在此期间改变 `LastIndex`。
⇒ `index > LastIndex ≥ persisted_index_`，四个 `max()` 全部返回 `index`（**防御性 no-op**）；
随后 `log_.ResetToBase(index, term)` 把 `LastIndex` 置为 `index`，于是 `persisted_index_ == LastIndex == index`，
语义 = "≤ index 的前缀由已发布的快照承载，WAL 从 base=index 重新开始"，**不存在"抬高到 WAL 未持久位置"**。
`last_applied_ = index` 也正确（快照恢复后状态机内容就是 index 处的完整状态）。

**残余风险（→ T04）**：
1. `wal_writer_->ResetAtBase(index, {}, nullptr)` 返回值被忽略（R-SNAP-03）：若 reset 失败，
   内存 `log_/commit/persisted/wal_base` 已经推进、`SetPosition` 也已前移，但磁盘 WAL 未从新 base 重启
   → 重启恢复可能重放旧段或丢失 base 之后的条目；`persist_errors_` 也不计数（R-SNAP-08）。
   T04-C2 必须补"失败 → `persist_errors_++` + `reply.success=false` + 不推进 `SetPosition` + 回滚内存 base"。
2. `max()` 使"失败后仍前进"不可观测（原本直接赋值还能看出魔法值），T04 修 R-SNAP-03 时应把注释改为
   "成功才前进"，并在测试 T-07 里用 fake `WalStorage` 让 `Truncate/Reset` 失败验证。
3. v1 `InstallSnapshot` 的 `persisted_index_/wal_base_index_` 仍是直接赋值（`:1611-1612`），
   但 v1 有同样的正向入口条件（`:1581-1586`）并检查了 `ResetAtBase` 返回值（`:1599-1607`）→ **无需改**，
   与 doc16 §1.3 "只改了 `install_base`" 一致。

**裁决：PASS**（`max()` 正确、无行为回退；R-SNAP-03 作为既有 P1 映射 T04，不归责于 00:47）。

### 3.4 R-INV-08：`ApplyCommitted` 的 `apply_mutex_`

- **实现**：`ApplyCommitted`（`:1455`）第一行取 `std::scoped_lock apply_serial(apply_mutex_)`（`:1468`）；
  原三段结构原样保留：锁内 `target/last_applied_` + 拷贝 entries（`:1477-1488`）→ **锁外** `ApplyBatch`
  （`:1490`）→ 锁内 `last_applied_ = max(last_applied_, target)`（`:1491-1492`）。
- **是否满足 C15-4 #1"逐字保留"**：是。`apply_mutex_` 只包住整段（外层串行），没有把 `ApplyBatch` 挪进 `latch_`、
  没有合并/拆分三段区间。
- **锁边（§7.3 有完整表）**：`apply_latch_ → apply_mutex_`（仅 `Apply` :2572→:1468）、
  `apply_mutex_ → latch_`（:1468→:1477/:1491）、`apply_mutex_ → host`（:1468→:1490 ApplyBatch）。
  反向：无。`ApplyCommitted` 不取 `apply_latch_`（LK15-04 保持）。
- **调用点核对（关键）**：`ApplyCommitted` 仅 3 个调用点，均**不持 `latch_`**：
  - `ReplicateOnce` 尾部（`:2188`）：`:2177-2186` 的 `latch_` 块已闭合；
  - `Propose` 成功分支（`:2264`）：等待循环的 `latch_` 块已闭合（`:2242-2258`）；
  - `Apply` 尾部（`:2677`）：`latch_` 块已闭合（`:2665-2675`），但仍持 `apply_latch_` → 得到 `apply_latch_ → apply_mutex_`。
  → **不存在 `latch_ → apply_mutex_`**，与 `TakeSnapshot` 的 `take_latch_ → latch_` 不构成环
  （当前 `TakeSnapshot` 不取 `apply_mutex_`；T09 计划加 `take_latch_ → apply_mutex_` 也与本序兼容，见 §7.3）。
- **语义**：修复的是"两个 applier 同时读到同一 `last_applied_=k`、各自 apply 同一批 `(k,T]`"（R-INV-08）；
  非幂等状态机（计数器/LogPrefix）不再重复生效，`LastApplied` 不再抖动。
- **副作用（登记）**：`ApplyBatch`（SQL 状态机可能秒级）期间其它 applier 排队 → follower ACK 延迟上升、
  `Propose` 返回变慢；这是正确性优先的代价，需 T-04/T-LK-05 量化（doc17 T09 C3/C1）。
- **残余**：`TakeSnapshot` 未进入同一串行区（R-SNAP-10 仍开，T09）；`apply_mutex_` 不是"包住快照标号+内容"的完整解。
- **裁决：PASS**。

### 3.5 B1：`SetMetrics` 锁外注册（ABBA 消除）

- **ABBA 机理证据**：`MetricsRegistry::Render()`（`metrics.cpp:83-89`）持 registry `latch_`（`:84`）后回调 gauge
  getter（`:93-95` 的 GAUGE 分支）；`ReplicaServer` 的 gauge 全部转调会取 `latch_` 的 getter
  （`Term/GetRole/LeaderId/LogSize/CommitIndex/LastApplied` 等，`:1634-1675`；peer 组 `PeerMatchIndex` 等 `:1707-1721`）
  ⇒ **registry → `latch_`**。旧代码 peer 段持 `latch_` 调 `RegisterGauge`（R0 快照 `:1661-1691`）⇒ **`latch_` → registry**
  → 与 `bustub-replica/main.cpp` "先起 HTTP、后 SetMetrics" 的窗口构成真实 ABBA（doc15 §6.3）。
- **新实现**：`:1697-1700` 只在 `latch_` 内拷贝 `cluster_ports_`，`:1702-1721` 在**释放 `latch_` 后**注册 peer gauge；
  前面的 30+ 个指标注册（`:1634-1690`）本来就在锁外。→ **`latch_` → registry 边被移除**。
- **指标面不变**：名称集合、注册顺序、gauge 惰性求值语义都不变（`Register*` 只在 registry 锁内 `push_back`，
  getter 只由 `Render` 调用，`metrics.cpp:64-81`）。
- **残余**：无定向 T-LK-01（HTTP 先行 + 并发 scrape + `timeout` 判挂起）；`metrics_test` 用的是安全顺序，覆盖不到。
  其它 `SetMetrics` 实现（`src/bustub_replica/sql_replica_service.cpp:41-49`）只注册 Counter、不取 `latch_`，不构成边。
- **裁决：PASS**（ABBA 已在代码层消除；验证任务 T05/T-LK-01）。

### 3.6 注释与契约（`tcp_transport.h` / `snapshot_service.*`）

- `tcp_transport.h:287-297`（`InstallSnapshot/InstallSnapshotChunk` 的 R-SNAP-01 契约）、
  `:387-394`（`apply_latch_` 锁序 + 快照路径）、`:418-441`（`apply_mutex_` 决策 + `last_applied_` 读写约束）
  与实现一致；`apply_mutex_` 的 4 条理由（为何不复用 `latch_`/`apply_latch_`）与 §3.4 的代码事实吻合。
- `snapshot_service.h:69-76` 的调用方契约（"必须由 `ReplicaServer::InstallSnapshotChunk` 持 `apply_latch_` 调用"、
  "不得持 `snapshot_stage_latch_` 反向取 `apply_latch_`"）与实现一致；
  `snapshot_service.cpp:237-240 / :305-308` 的临界区说明与 `:262` 起的 `stage_lock` 作用域一致。
- **残余**：doc15 C15-7 要求的"13 个回调契约表"仍未写入 `snapshot_service.h`（R-SNAP-07 → T04-C6）；
  C15-2/3/4 十条契约只落地了片段（→ T05/T07）。
- **裁决：PASS**（纯注释、与实现一致、无行为变化）。

### 3.7 改动审计结论

- 6 处改动 = **4 行为 + 2 注释**，全部有 doc14/doc15 的明确授权，**无越界、无计划外第 5 处**。
- **无 P0**：无自锁（3 个 `apply_latch_` 点都在入口、无 `latch_` 内获取）、无 ABBA（无 `latch_ → apply_mutex_`、
  无 `latch_ → apply_latch_`、无 `latch_ → registry`）、无 UAF（未改生命周期）、无提交点回退（`max` 单调）。
- **残余**：R-SNAP-03（`ResetAtBase` 失败被忽略，T04）、R-SNAP-02 性能（每块 adopt fsync，T04）、
  R-SNAP-04/07/10（T04/T09）、无定向测试（T05/T09）。

---

## 4. T01 R0b 回滚基线核验（独立复验）

**结论：T01 验收全部满足；R0b 可作为 S4/S5 的 `before` 回滚点。R0（00:21）已过期，只能作审计参照。**

| 检查项 | T01 验收要求 | 本审计实测 | 判定 |
|---|---|---|---|
| 文件数 | ≥100 distinct | **226**（`SHA256SUMS` 226 行、`files/` 226 个、`FILELIST.tsv` 226 行） | ✅ |
| 校验 | `sha256sum -c` 全 OK | **226 OK / 0 FAILED**（`audit/r0b_sha256_verify.log`） | ✅ |
| 覆盖 doc16 §9.2–§9.4 缺口 | 17 新增 + 8 修改 + 4 文档 | **17/17、8/8、4/4 全部在基线内**（`audit_checks.log` 由 doc16 表格反查） | ✅ |
| R0 交叉校验 | 7 同 + 4 变（doc16） | `_meta/r0_cross.tsv`：7 SAME + 4 CHANGED_AS_DOC16，4 个 SHA 与 doc16 §1.3 一致 | ✅ |
| 与当前工作区一致 | （隐含：baseline 即当前状态） | 226/226 逐字节一致，drift=0（`audit_checks.log` 第 1 节） | ✅ |
| 恢复 dry-run | 全 OK + 目录 diff 无差异 | `_meta/`：`restored_ok=226`、`dryrun_dirs=13`、`dryrun_dirs_with_diff=0` | ✅ |
| guard 不变量 | 根/子目录 `CMakeLists.txt` 不变 | 18 个 CMakeLists 与 `_meta/guard_after.tsv` **18/18 一致** | ✅ |
| `third_party/` 不动 | digest 前后一致 | `tp_digest_before = tp_digest_after = 31831bf0…`、`tp_stable=yes` | ✅ |
| T01 写范围 | 只写 `artifacts/rollback/R0b_20261127/**` | 08:52:46（R0b 快照起点）后 `src/test/scripts/tools` 无任何 mtime 更新（`audit_checks.log` 第 10 节） | ✅ |

**R0b 内容结构**（MANIFEST §1.2）：13 个目录 = `src/include/replication`(36) + `src/replication`(20) +
`src/bustub_replica`(5) + `src/include/bustub_replica`(6) + `tools`(47) + `test/replica`(7) + `test/recovery`(34) +
`src/catalog`(5) + `src/storage/table`(4) + `src/storage/index`(6) + `src/concurrency`(5) + `scripts/linux`(33) +
`docs/整合`(18)，合计 226 / 2,384,238 B。

**恢复命令**（T01 MANIFEST §3，PowerShell，仓库根目录）：

```powershell
Copy-Item -Recurse -Force artifacts\rollback\R0b_20261127\files\* .
cd artifacts\rollback\R0b_20261127
sha256sum -c SHA256SUMS      # 226 OK / 0 FAILED
```

**已过期的 R0**：`artifacts/rollback/R0_20261127/`（11 文件，00:21）中 4 个文件已被 00:47 改动
（`tcp_transport.h/.cpp`、`snapshot_service.h/.cpp`），**直接全量恢复会重新引入 SetMetrics ABBA /
InstallChunk 无 apply_latch_ / install_base 回退 / 无 apply_mutex_ 四个问题**（doc16 §9.5 已警告）。
R0 只可作 7 个逐字节未变文件的参照。→ **S4 及后续任务一律用 R0b。**

---

## 5. T02 全量 CI 基线证据核验（独立复算）

> 本审计**没有重跑 CI**，只验证 T02 证据包的完整性/自洽性，并对关键数字做独立复算（脚本见附录 B）。

### 5.1 Linux 侧（WSL2 Ubuntu，g++ 15.2.0 / 16 vCPU / 15 GiB）

| 检查项 | T02 声明 | 本审计复算 | 判定 |
|---|---|---|---|
| 全量 `ci.sh`（非 quick） | 6 次：run1 FAILED(asan)、run2 PASS、run3 FAILED(backup)、run4/5/6 PASS | `ci_full_stdout.log` 的 `RESULT:` 与 run1 monitor capture 逐条一致 → **4 PASS / 2 FAIL** | ✅ 一致（非"6/6 PASS"） |
| 每阶段用例数 | 38 target / 209 用例/阶段 | 5 次归档 × 4 构建 × 38 日志 = **760 个二进制运行**，每个 `[==========] 209 tests`，`no-passed-lines=0` | ✅ |
| TSan | 0 警告（含 lock-order-inversion） | `grep -rlE "WARNING: ThreadSanitizer" runs/ targeted/` → **0 文件** | ✅ |
| ASan / Leak / UBSan | 0 报告 / 0 `runtime error` | 同 grep → **0 命中**（run1 例外见 §5.2） | ✅（带 F1 注记） |
| Valgrind | 0 error / 0 leak | `runs/run*/ci_valgrind.log` 有 `ERROR SUMMARY: 0 errors` 与 no leaks | ✅ |
| coverage | 79.8%（4021–4023/5040），函数 92.6%（349/377） | 直接从 `ci_cov_repl.info` 的 `DA:` 记录复算：run2–4 = 4021/5040、run5–6 = 4023/5040，**79.8%** | ✅ |
| p4 / p5 / stress | 6/6 / 6/6 / 6/6 | `runs/run*/ci_p4.log`、`ci_p5.log`、`ci_stress.log` 内容一致 | ✅ |
| backup | 全量 5/6 + 单独 ×10 = 10/10 | `runs/run3/ci_backup.log` 有 `raftctl: no leader`；`targeted/backup_repeat/iter1..10.log` 均 ALL PASS | ✅ |
| 39 测试文件 | 38 自动 + `log_recovery_test` 手工 PASS | `targeted/flake/log_recovery_test.log`：`[  PASSED  ] 1 test.` | ✅ |
| 源码一致性 | 632 文件 Windows↔WSL 全同；跑前/跑后 Windows 不变 | `sync/sha_win.txt` 632/632 = 当前工作区；`sha_diff.txt` 只多 1 个 `__pycache__/*.pyc`（非源码） | ✅ |
| flake 基线 | `multi_node ×20`、`LeaderNoopCommitsBeforeRead ×10`、`tcp_robustness ×10`、`symmetric_raft ×3` 全 0 失败 | `targeted/summary.txt` 一致 | ✅ |

**T02 的 G0（Linux 侧）自评"条件性 PASS"成立**：量化门槛全部达标，2 次失败均为阶段级 flake 且有复跑归因；
但严格口径 `RESULT: PASS` 只达到 4/6 → **达不到 doc17 §5 G0 的"`RESULT: PASS`"字面要求**，
需要 lead 明确"接受已归因 flake"（建议：采纳，F1/F2 均为环境/脚本级，且 run2/4/5/6 任一次满足）。

### 5.2 flake 归因核验

- **F1（run1 ASan FAILED）**：run1 stdout 无任何 `FAILED: build-asan/test/<target>`；被捕获的构建日志
  `[88/88]` 成功；ASan 测试阶段单独复跑 ×10 = 380 个二进制运行 0 失败；其后的 5 次全量 ASan 阶段全 ok。
  → 证据链自洽，"不可复现的一次性阶段失败"。**但 run1 的 `/tmp/ci_asan_*.log` 已丢（tmpfs）**，无法 100% 复核 → 证据缺口。
- **F2（run3 online backup FAILED）**：`verify_backup.sh` 三节点 10 s 未选出 leader（`raftctl: no leader`），
  单独复跑 ×10 全 PASS；6 次运行源码完全相同 → 既有脚本层 flake（R-Plan-05 类），与源码无关。
- 两者都**不是** T04/T05/T09 的回归证据；T02 的"条件性 PASS"口径可接受。

### 5.3 Windows 侧：OPEN（P0 阻塞）

| 项 | 现状 | 证据 |
|---|---|---|
| Windows 全量构建 | **未执行**（lead 要求不触碰 `build/`） | `windows_summary.md` "STATUS: NOT RUN" |
| Windows 39 test | **未执行** | 同上 |
| B9 红测登记 | 未在本轮重新登记（doc14 B9 记录：`chunked_snapshot_test` 4/5 红，根因 `SnapshotStore::SaveFromFile` 对只读句柄 `_commit` EBADF） | doc14 §8-B9、`windows_summary.md` |
| POSIX-only skip 清单 | 未重新登记（`multi_node_test`/`prevote_test` 整文件 POSIX-only 等） | doc14 B9、doc15 §8.2 |
| `build/.ninja_log` | mtime **2026-11-26 22:55:43**（未推进；Windows 二进制落后 00:47 源码） | `stat build/.ninja_log` |
| Windows 源码 | 632 文件 SHA 与 08:54 基线一致（T02 未改源码） | `sync/sha_win.txt`、`WINDOWS_REPO_UNCHANGED` |

→ **G0 的 Windows 判据未满足**；这也让 T04/T07/T08 的"Windows 构建"验收无法按 doc17 原样执行。**必须新增 T02-Windows 子任务**（§12）。

### 5.4 "假绿"与证据缺口清单（必须写进终审，不能默认全绿）

| # | 假绿/缺口 | 影响 | 处理 |
|---|---|---|---|
| 1 | Windows "未跑" 不等于 Windows "绿" | 不能用 Windows 结论做验收 | T02-Windows 补证 |
| 2 | `format check` 显示 `ok*`，实际是 `skipped：clang-format 未安装` | 格式门禁名存实亡 | 登记；S6 前装 clang-format 或显式豁免（T16） |
| 3 | 全量 CI 只有 4/6 次 `RESULT: PASS`（2 次阶段 flake） | 严格 G0 字面不达标 | lead 决策：接受已归因 flake 或重跑到 1 次干净 PASS |
| 4 | run1 ASan 日志丢失、run1 TSan build 日志丢失 | F1 无法逐 target 复核；TSan 构建来源只能靠"stage ok"推断 | 登记；后续 run 已把 `/tmp` 日志拷出 |
| 5 | R-SNAP-01 / R-INV-08 / SetMetrics 三处修复**无定向测试** | "代码改了"≠"行为验证过"（ABBA/重复 apply 都要并发用例） | T-LK-01（T05）、T-LK-04/T-04/T-05（T09） |
| 6 | TSan 0 只证明"已观测路径无倒序" | 不能证明所有分支无 ABBA | 同上；T-LK-02 静态检查 + T-LK-01/04/05 |
| 7 | coverage 口径只覆盖 `src/replication/*` | 不含 `src/bustub_replica` SQL 层，不能外推整体 | 登记（doc11 同口径，可比） |
| 8 | `ci.sh` TARGETS 38、`log_recovery_test` 未进 CI | 该 target 以后回归不会被发现 | T16 S6-3 或 lead 批准 T02 单行改动 |
| 9 | POSIX-only 用例在 Windows 整体 skip | Windows 功能覆盖有限 | T02-Windows 登记 skip 清单 |
| 10 | 无 git；R0b 是文件快照 | 无法 bisect；回滚粒度=文件 | 每任务建 R* 基线 + patch（§10） |
| 11 | 新锁边（`apply_latch_ → stage_latch_`）只做静态审计 | 并发安装/AE 场景未被针对性压测 | T-LK-04 |
| 12 | doc15/doc17 的部分数字在 00:47 后过期 | 误导后续迁移 | T16 回填（§7.4/§8.3） |

### 5.5 结论

- **T02 Linux 侧：条件性 PASS**（证据完整、数字可独立复算；2 次 flake 已归因；4/6 全量 PASS 而非 6/6）。
- **T02 Windows 侧：OPEN / 未满足** → G0 未闭合（P0 阻塞，见 §11.2）。
- T02 未改源码（与 R0b/审计三方互证）✅；`ci.sh` 仍 38 target（未按任务卡补 `log_recovery_test`，属 lead 指示偏差）→ 遗留项。

---

## 6. doc14 B1–B10 状态（以代码为准）

### 6.1 状态表

| ID | doc14 级别 | 当前状态 | 代码/证据 | T03 裁决 | 任务 |
|---|---|---|---|---|---|
| **B1** 死字段/恒 0 指标/SetMetrics ABBA/锁层级 | P0 | 🟡 大部分完成 | 13 个死字段已删（`tcp_transport.h` grep 0 命中）；`raft_snapshot_send_ratio` 全仓 0 引用；**SetMetrics 锁外注册已修（本审计 PASS，§3.5）**；锁层级只落地片段（C15 未完整写入头文件） | 代码侧 PASS；缺 T-LK-01 + 契约落地 | T05（T-LK-01 + 头文件契约）、T07（`raft_node.h`） |
| **B2** 纯函数接线/客户端消息头 | P0 | 🟡 部分 | 纯函数已接线（`MajorityIndexLocked`/`AdvanceCommitLocked`/`ResetElectionDeadlineLocked` 均转发，`cpp:1828-1851`）；**客户端 4 结构体仍在** `tcp_transport.h:51-76`；消费方仍 include `tcp_transport.h`（`in_memory_raft_transport.h:11`、`snapshot_service.cpp:14`、`client_transport.h:7`、`tcp_client_transport.h:8`） | 部分，符合 doc17 §1.1-S2d 声明 | T06 |
| **B3** 测试进 CI / P0 覆盖 | P0 | 🟡 部分 | `ci.sh` TARGETS 38（含 `raft_state/raft_node/raft_p0_regression/transport_port/sql_replica_service`）；6 个 P0 用例在 CI 中真实跑过（§5.1）；**缺 `log_recovery_test`**；P0-2 并发测试仍缺（T-03/T-04/T-05） | 部分 | T02-Windows / T05 / T09 |
| **B4** higher-term 回调契约 | P1 | 🟡 部分 | `StepDownLocked` bool + `assert(term>current)` ✅；7+1 同 term 降级统一 `BecomeFollowerLocked` ✅；getter 角色保护 ✅；**`on_higher_term` 仍 void 且吞掉落盘失败**（`snapshot_service.h:32`、`cpp:1149`）；**`adopt_leader` 失败 `reply.term=0`**（`snapshot_service.cpp:246-249`） | 两个残留仍开 | T04-C4/C5 |
| **B5** P0-2 性能取舍 | P1 | ✅ 决策完成 | doc15 §9.3-4 明确"方案 A（接受串行化），S4/S5 不得为吞吐撤锁"；警告尚未写进 `raft_node.h` | 决策 PASS；注释待补 | T07 |
| **B6** 生命周期/线程契约 | P1 | ❌ 仍开放 | `StartRaft/StopRaft` 无锁（`cpp:1795-1808`）、`Start()` 不可重入（`:1215`）、`Shutdown` 无 `stopping_`（`:1810-1816`）、运行期 setter 仍可替换裸指针、无 `lifecycle_latch_`/状态枚举 | 未动 | T05 |
| **B7** 快照/Apply 正确性 | P2（S5b 前） | 🟡 部分（本轮被审计的 3 项代码完成） | ✅ R-SNAP-01（v2 持 `apply_latch_`，本审计 PASS）；✅ `install_base` max（本审计 PASS）；✅ R-INV-08（`apply_mutex_`，本审计 PASS）；❌ R-SNAP-02/03/04/07/10、R-INV-09 仍开（§7.2）；❌ 三处修复无测试 | 部分 | T04、T09 |
| **B8** 回滚基线 | P1 | ✅ 已闭合 | T01 的 `R0b_20261127`（226 文件）本审计复验通过；R0 过期说明已登记；无 git（D6 决策） | PASS | —（已闭环） |
| **B9** Windows 红测 | P2 | ❌ 仍开放 | 根因已定位（`snapshot_store.cpp` `fopen("rb")` + `file::SyncFile` → Windows `_commit` EBADF）；Windows 未跑，红测状态未复核 | 未动 | T17（+ T02-Windows） |
| **B10** 文档同步 | P3 | ❌ 仍开放 | `00_总纲` 索引只到 11；`11` §4.2/§4.3 过期；doc12/13/14/15 状态标记过期；`raft_node.h:82-90` 多数派注释公式错误（代码正确） | 未动，且新增 doc15 过期点 | T16 |

### 6.2 与 doc17 §1.1/§1.2 的对账

- doc17 §1.1/§1.2 的状态与代码逐条一致（S3a/S3b ✅、B1 🟡、B2 🟡、B3 🟡、B4 🟡、B5 ✅、B6 🟡、B7 🟡、B9 ❌、B10 ❌）；
  本审计对 B1/B7 的"代码完成"部分给出了独立复核（§3），结论：**声明属实，但缺"行为验证"（测试）**。
- **差异 1（B8）**：doc17 写作时 B8 为 🟡（R0 过期），但 T01 已完成 R0b 且本审计复验通过 → 应回填为 ✅（T16）。
- **差异 2（B1 的锁层级）**：doc17 说"B1 也已修"，严格说 B1 的 SetMetrics/死字段部分已修，
  "锁层级写进头文件"只完成片段（doc17 §1.1-S3c 自己也标 🟡）→ 表述应统一为"部分"。
- **差异 3（doc17 §1.2-R-INV-08 "✅ 代码，❌ 测试"）**：与事实一致；本审计确认"测试仍缺"是当前最大质量缺口之一。

### 6.3 `raft_node.h` 多数派注释（B10-①）的独立确认

- 实现（`raft_node.cpp:69-83`）：降序排序后取 `matches[n/2]`；该位置左侧（含自身）元素数 = `n/2 + 1`，
  对 n=1/2/3/4/5 均等于多数派 `floor(n/2)+1` → **代码正确**。
- 注释（`raft_node.h:82-90`）写 "`n - n/2 = ceil(n/2)` 个节点 >= 它"：n=4 时实际 3 个、公式给 2 → **注释错误**。
- 定级维持 P3（文档），随 **T16/S6-1** 修正；**不要**在 S4 机械搬迁里"顺手改代码"。

---

## 7. doc15 锁序/线程契约合规核验

### 7.1 C15 十条契约（与本轮相关项）

| 契约 | 要求摘要 | 当前状态 | 证据/缺口 |
|---|---|---|---|
| C15-1 | `latch_` 同一对象换所有者、字段与锁同 commit 搬 | ⏳ S4a/S4b 未开始（当前仍是 `ReplicaServer` 持有） | 结构未变；T07/T08 |
| C15-2 | 4 条有序边 + 7 条禁止反向边 | ✅ 00:47 后**最后一条违规边（`latch_ → registry`）已消除**；`apply_mutex_` 插入是对 `apply_latch_ → latch_` 边的细化，保持偏序 | §3.4/§3.5；TSan 0 |
| C15-3 | `latch_` 临界区禁令（2 条历史例外：`PersistHardStateLocked` fsync、`log_append_latch_` 内 WAL 等待） | 🔒 未新增违规；`SetMetrics` 修复移除了原有违规 | 代码评审；§3.5 |
| C15-4 | 9 条"释放后重取"结构逐字保留 | ✅ `ApplyCommitted` 三段结构保留（新增外层串行锁未合并区间）；`Apply`/`ReplicateOnce`/`Propose` 未动 | `cpp:1455-1493`、`:2570-2679` |
| C15-5 | 两把外层锁不嵌套；`ApplyCommitted` 不得取 `apply_latch_`；**若加 `apply_mutex_` 顺序必须 `apply_latch_ → apply_mutex_ → latch_`**；`InstallChunk` 全程持 `apply_latch_`；`install_base` max + 失败回滚 | 🟡 前 4 条 ✅（本审计 PASS）；**"失败回滚"❌（R-SNAP-03）** | §3.2/§3.3/§3.4；T04 |
| C15-6 | 线程所有权 + 生命周期锁 + 幂等（S4b） | ❌ 未开始 | T05/T08 |
| C15-7 | 13 回调契约表；`on_higher_term` void→bool 独立 commit | 🟡 仅 `InstallChunk` 写了契约；回调表未写；B4 残留未修 | `snapshot_service.h:69-76`；T04-C6 |
| C15-8 | 配置冻结/setter 策略 | ❌ 运行期 setter 仍可替换 | T05 |
| C15-9 | registry 生命周期包住 server + HTTP 先停 | ⚠ 约定未代码化 | T05/Phase 5 |
| C15-10 | 时序常量不动（10ms/1ms/2s/10s/3×） | ✅ 本轮未改任何常量 | `git diff` 无常量 hunk |

### 7.2 doc15 §6.1 LK15-01..16 状态更新（相对 00:19 原文）

| ID | doc15 原状态 | 本审计更新 | 证据 |
|---|---|---|---|
| LK15-01 SetMetrics ABBA | ❌ 仍存在 | **✅ 代码已修（本审计 PASS）**，缺 T-LK-01 定向测试 | §3.5 |
| LK15-02 快照发送在锁外 | ✅ 当前锁外 | 🔒 保持（未动） | `cpp:2188` 前后 |
| LK15-03 service 锁 → 回调 `latch_` | 🔒 合法 | 🔒 保持；契约文档只完成一半（R-SNAP-07） | §3.6、T04-C6 |
| LK15-04 Apply 持 `apply_latch_` → ApplyCommitted | 🔒 不取 | 🔒 保持（且新增 `apply_mutex_` 不违反） | §3.4 |
| LK15-05 `latch_` 内调 Propose/StartElection | 🔒 无 | 🔒 保持 | 代码 |
| LK15-06 `apply_latch_`/`log_append_latch_` 不交叉 | 🔒 无交叉 | 🔒 保持 | 代码 |
| LK15-07 InstallChunk 无 `apply_latch_` + install_base 无条件回退 | ❌ 仍存在 | **🟡 部分修复**：R-SNAP-01 已修（v2 持锁）、install_base max 已修（本审计 PASS）；**失败回滚未做（R-SNAP-03）**；无 T-LK-04 | §3.2/§3.3 |
| LK15-08 ApplyCommitted 无公共互斥 / TakeSnapshot 未串行 | ❌ 仍存在 | **🟡 部分修复**：`apply_mutex_` 已串行 applier（本审计 PASS）；**TakeSnapshot 仍未纳入**（R-SNAP-10） | §3.4、T09 |
| LK15-09 `latch_` 内 fsync（`PersistHardStateLocked`） | ⚠ 仍存在 | ⚠ 保持（历史例外，doc15 §9.3-4 接受） | 代码 |
| LK15-10 `locks_[i]` 双持 | 🔒 单锁 | 🔒 保持 | 代码 |
| LK15-11 `ShouldDrop` sleep 在锁外 | 🔒 正确 | 🔒 保持 | 代码 |
| LK15-12 `stop_latch_` join / `StartRaft/StopRaft` 无锁 | ❌ | ❌ 仍未防护 | T05 |
| LK15-13 运行期 setter 竞争/UAF | ⚠ | ⚠ 仍未收口 | T05/T08 |
| LK15-14 指标 lambda 捕获 this 无注销 | ⚠ | ⚠ 未变 | Phase 5（R-TH-08 豁免） |
| LK15-15 Shutdown 无 `stopping_` | ⚠ | ⚠ 未变 | T05 |
| LK15-16 快照发送在 raft 线程（最坏 24s） | ⚠ 新观察 | ⚠ 未变（S5c/S5d 前评估） | T13 |

### 7.3 `apply_mutex_` 的合法边与反向边核验（Q5 核心）

| # | 合法边 | 代码证据 | 是否可形成反向 | 判定 |
|---|---|---|---|---|
| E1 | `apply_latch_ → apply_mutex_` | `Apply()` :2572（`apply_latch_`）→ `ApplyCommitted()` :1468（`apply_mutex_`） | 反向 `apply_mutex_ → apply_latch_`：`apply_mutex_` 唯一获取点 `:1468`，函数内不取 `apply_latch_` → 无 | ✅ |
| E2 | `apply_mutex_ → latch_` | `:1468` → `:1477`（读 target/拷贝 entries）、`:1491`（写回 `last_applied_`） | 反向 `latch_ → apply_mutex_`：3 个调用点都不持 `latch_`（§3.4）→ 无 | ✅ |
| E3 | `apply_mutex_ → StateMachineHost::latch_` | `:1468` → `:1490` `state_machine_host_->ApplyBatch(entries)` | 反向：host 从不取 Raft 锁（doc15 §2.1 #8）→ 无 | ✅ |
| E4 | `apply_latch_ → apply_mutex_ → latch_` 的偏序细化 | 与 doc15 C15-5-2 原文一致："顺序必须是 `apply_latch_ → apply_mutex_ → latch_`" | 与现有 `apply_latch_ → latch_` 边一致，无新环；T09 计划的 `take_latch_ → apply_mutex_`（`take_latch_ → apply_guard(apply_mutex_) → latch_`）也可加入（当前无 `apply_mutex_ → take_latch_` 路径） | ✅ |
| 禁止边 | `latch_ → apply_latch_`（F1） | `apply_latch_` 3 个获取点（:1566/:1571/:2572）全在函数入口，均在取 `latch_` 之前；`ApplyCommitted` 不取 `apply_latch_` | 无 | ✅ |
| 禁止边 | `apply_latch_ → take/stage/send` 的两套 service 锁交叉（F6） | v2 install 取 `stage_latch_`（`apply_latch_` 外层），`TakeSnapshot` 取 `take_latch_`；两者互不相交（`take` 不取 `stage`，`stage` 不取 `take`） | 无 | ✅ |
| 禁止边 | `latch_ → registry`（LK15-01） | `SetMetrics` 已锁外注册（§3.5） | 无 | ✅ |

> **"4 条合法边"的口径说明**：doc17 T03-Q5 原文提到"新加 `apply_mutex_` 的 4 条合法边"，但 doc13/14/15/17 均未给出该 4 条边的显式清单；
> 本审计将其解释为**上表 E1–E4（含未来 T09 的 take→apply 边）**，并逐条验证了反向边不存在。建议 T16 在 doc17/doc15 里补一句显式定义。

### 7.4 doc15 过期点（00:47 后未回填 → T16）

| # | doc15 位置 | 过期内容 | 现状 |
|---|---|---|---|
| 1 | §2.1 表 #2 | `apply_latch_` "2 处：`Apply()`、`InstallSnapshot()`" | 实际 **3 处**（+ `InstallSnapshotChunk` `:1566`） |
| 2 | §2.4 末条 | "**`apply_mutex_` 不存在**：……锁已经被删了" | 已存在（`tcp_transport.h:441`） |
| 3 | §3.1 矩阵 | `apply_latch_` × take/stage/send = `✗`；无 `apply_mutex_` 行列 | `apply_latch_ → stage_latch_` 已被 C15-5-3 规定实现；需新增 `apply_mutex_` 列/行 |
| 4 | §3.2 合法链 | 8 条，未含 `apply_latch_ → apply_mutex_`、`apply_mutex_ → latch_/host` | 需补 2–3 条 |
| 5 | §6.1 LK15-01/07/08 | 均标 ❌ 仍存在 | 本审计已更新（§7.2） |
| 6 | §897 附近"文档缺陷"表 | "`tcp_transport.h:406-410` 注释……S4a 改注释时订正" | 00:47 已订正为 `apply_mutex_` 契约注释 |
| 7 | §2.1 合计 | `std::scoped_lock` 93 处 | 现 95 处（+2） |

---

## 8. doc16 清单与 doc17 计划核验

### 8.1 doc16（修改文件清单）核验

| 检查项 | 结果 |
|---|---|
| §1.3 的 4 文件 numstat | 本审计 `git diff --no-index --numstat` = `42/5、44/7、8/0、8/0` → **完全一致** |
| §1.3 的行为变化 4 处 | 与 §3.1 的 4 个 hunk 一一对应；`snapshot_service.*` 纯注释 → 一致 |
| §1.3 的 4 个 SHA256 | 与当前/文档完全一致 |
| §9.2 的 17 个新增代码/测试 | R0b 基线 **17/17 覆盖**（本审计用 doc16 表格反查 FILELIST） |
| §9.3 的 4 篇文档 | R0b **4/4 覆盖** |
| §9.4 的 8 个被修改文件 | R0b **8/8 覆盖** |
| §9.5 的 R0 交叉校验 | 7 同 + 4 变（SHA 与 doc16 一致）→ 一致 |
| 结论 | **doc16 可作为 T01/T03 的可靠输入**；其"R0 未覆盖 17+8+4"的结论经 R0b 实测全部闭环 |

### 8.2 doc17 T03 任务卡自检

见 §0.1；补充：

- **依赖满足**：T01（R0b）✅；T02（CI 证据）✅（以"条件性 PASS + Windows OPEN"的形式交付，本审计按任务卡
  "PASS 或失败已全部归因"的口径接受其 Linux 结论）。
- **写范围合规**：只写本报告 + `artifacts/ci/20261127_baseline/audit/**`；未写源码/构建目录/CMake/scripts。
- **8 问**：Q1–Q8 全部作答（§2），每问带 `file:line` 或命令证据。
- **哈希不变量**：14 文件审计前后一致（§1.4）。
- **报告含证据缺口与假绿**：§5.4。

### 8.3 doc17 自身的问题/待 lead 决策项

| # | 问题 | 建议 |
|---|---|---|
| 1 | **G0 要求 Windows 全构建，但 lead 指示 ci-runner "不要触碰 Windows build/"** → T02 只交了 Linux 侧；G0 字面不达标 | 新增 **T02-Windows** 子任务（§12-N1）；由 lead 明确"接受条件性 G0"或要求补跑 |
| 2 | `ci.sh` TARGETS 仍 38（T02 任务卡允许补 `log_recovery_test`，但 lead 要求不改脚本） | T16-S6-3 或 lead 批准后单行补 |
| 3 | §0.1 "79 行出现 `latch_`" 不可复现：实测 `\blatch_` 83 行、含 `apply_latch_/log_append_latch_` 等 101 行、`lock(latch_)` 69 处 | T16 回填时用统一命令并注明口径（不影响结论） |
| 4 | T03 卡 Q5 的"`apply_mutex_` 的 4 条合法边"在文档中无定义 | T16 在 doc15/doc17 补显式清单（本报告 §7.3 可作为底稿） |
| 5 | §1.1 的 B8 仍标 🟡（R0 过期） | T01 完成后应回填 ✅（T16） |
| 6 | §6.7 的 "00:47 修复若审计有误→NO-GO" 条款 | 本审计结论为**无 P0 / 实现正确** → 条款满足；可继续主链 |
| 7 | 计划的主链（T04→T05→T06→T07）与"T03 GO 即可进 S4"的直觉不一致 | 以 §4.1 主链为准：**T03 GO 只放行 T04**，S4a 还需 T04/T05/T06 + G0/G2 |

---

## 9. 审计发现的风险登记与任务映射

> 级别沿用 doc13/15：P0 = 阻塞 S4 入口；P1 = 进 S4b/S5 前必须；P2 = 记录/随批次修；P3 = 文档。

| ID | 级别 | 发现 | 证据 | 映射任务 |
|---|---|---|---|---|
| A-01 | **P0（流程）** | T02 Windows 侧未执行 → G0 未闭合；Windows 二进制落后源码 | §5.3、`build/.ninja_log` 22:55 | **T02-Windows（新）** |
| A-02 | **P0（流程）** | T04/T05/T06 未开始，S4a 主链前置未完成 | doc17 §4.1 | T04→T05→T06 |
| A-03 | P1 | R-SNAP-03：`install_base` 忽略 `ResetAtBase` 返回值（`max()` 后更隐蔽） | `cpp:1193`、§3.3 | T04-C2 |
| A-04 | P1 | R-SNAP-04：v2 收尾"先 publish `SaveFromFile` 再 `RestoreFromFile`"，restore 失败留半安装 | `snapshot_service.cpp:310-321` | T04-C3 |
| A-05 | P1 | R-SNAP-02：每块 `adopt_leader` 落盘（fsync 在 `apply_latch_`/`latch_` 内） | `snapshot_service.cpp:246`、§3.2 | T04-C1 |
| A-06 | P1 | R-SNAP-07：13 回调契约表未写入 `snapshot_service.h` | §3.6 | T04-C6 |
| A-07 | P1 | R-SNAP-10：`TakeSnapshot` 不在 `apply_mutex_` 串行区（标号可能落后内容） | `snapshot_service.cpp:23-47`、§3.4 | T09-C1 |
| A-08 | P1 | B4 残留：`on_higher_term` void 吞失败；`adopt_leader` 失败 `reply.term=0` | `snapshot_service.h:32`、`cpp:1149`、`snapshot_service.cpp:246-249` | T04-C4/C5 |
| A-09 | P1 | B6：生命周期锁/幂等/stopping/setter 冻结未落地 | `cpp:1215/1795/1803/1810` | T05 |
| A-10 | P1 | **00:47 三处修复无定向测试**：T-LK-01（SetMetrics ABBA）、T-LK-04（install vs AE）、T-04/T-05（重复 apply/快照标号） | §5.4 #5/#6 | T05、T09 |
| A-11 | P1 | doc15 已过期（`apply_mutex_` 不存在等 7 处） | §7.4 | T16 |
| A-12 | P2 | v2 安装每块持 `apply_latch_` 跨 stage IO → follower ACK 延迟（性能非正确性） | §3.2 | T04/T-LK-04 量化 |
| A-13 | P2 | R-INV-09：`MajorityIndexLocked` self 进度仍用 `log_.LastIndex()` 而非 `persisted_index_` | `cpp:1834-1839` | T09-C2 |
| A-14 | P2 | v1/v2 安装互斥不一致（R13）与本轮"leader append 不取 `apply_latch_`"的跨域理论窗口 | doc12 §6-1、§3.2 | Phase 6（D3 不合并） |
| A-15 | P2 | `ci.sh` 38 target（缺 `log_recovery_test`）；format check 实为 skipped | §5.1/§5.4 | T16-S6-3 / lead 决定 |
| A-16 | P2 | `artifacts/rollback/patches/` 不存在（doc17 §9.1 要求每任务存 patch） | `ls` 无此目录 | T04 起每种任务补 |
| A-17 | P3 | `wal_base_index_` 的 `max(load(), index)` 是"原子 load+store"而非 RMW；当前所有写入都在 `latch_` 内，无实际竞争 | `cpp:1190` | T04 顺手改 `exchange`/注释 |
| A-18 | P3 | `raft_node.h:82-90` 多数派注释公式错误（代码正确）；doc17 §0.1 的 latch_ 计数、00_总纲索引过期 | §6.3/§8.3 | T16 |

---

## 10. 回滚点与恢复演练

| 基线 | 内容 | 状态 | 用法 |
|---|---|---|---|
| `R0_20261127`（00:21，11 文件） | 复制层核心 11 文件 | **已过期**（4 文件被 00:47 改） | 只可参照 7 个未变文件；**禁止全量恢复** |
| `R0b_20261127`（08:52–09:04，226 文件） | 工作区 13 目录全量快照 | **✅ 有效**（本审计 226/226 复验） | S4/S5 及 T04–T17 的 `before` 回滚点 |
| `artifacts/rollback/patches/` | 每任务 `diff -u` 补丁 | ❌ 尚不存在 | T04 起按 doc17 §9.1 创建（`R1-C*.patch`…） |
| 本报告 | `docs/整合/18_Phase4终审.md` | 新增（无源码影响） | 回滚 = 删除本文件 + `artifacts/ci/20261127_baseline/audit/` |

**R0b 恢复（Windows 侧，dry-run 已通过）**：

```powershell
cd C:\Users\Administrator\Desktop\bustub-master
Copy-Item -Recurse -Force artifacts\rollback\R0b_20261127\files\* .
cd artifacts\rollback\R0b_20261127
sha256sum -c SHA256SUMS        # 226 OK / 0 FAILED
```

**本审计的 R0→当前补丁**（审计证据，不是正式 `patches/`）：`artifacts/ci/20261127_baseline/audit/gitdiff_R0_*.patch`
（4 个文件；可直接 `git apply` 或 `patch -p1` 复核 00:47 改动）。

---

## 11. 门禁判定：GO / NO-GO

### 11.1 Gate-A（T03）判定 = **PASS / GO**

- **依据**：8 问全部有结论（§2）；00:47 改动 4 处行为 + 2 处注释全部在允许范围、实现正确、无 P0（§3）；
  T01 证据复验通过（§4）；T02 Linux 证据复验通过（§5）；源码审计前后 SHA 一致（§1.4）；
  `lint_docs` PASS（§13.2）。
- **条件（已在 §9 映射，不改变 Gate-A 结论）**：
  1. Windows G0 补证（A-01 → T02-Windows）；
  2. 00:47 修复的定向验证（A-10 → T05/T09）；
  3. doc15/doc17 回填（A-11/A-18 → T16）。
- 因此：**00:47 修复"已审计"，可作为 S4 起点；doc17 §6.7 的"不得带着未审计的修复进 S4"条款满足。**

### 11.2 S4 `RaftCore` 入口判定 = **NO-GO（当前）**

| # | 阻塞项 | 判据来源 | 当前证据 | 解除条件 → 任务 |
|---|---|---|---|---|
| 1 | **G0 Windows 未闭合** | doc17 §5-G0：Windows 全构建 + 可运行 target 全绿（B9/POSIX 例外登记） | Windows 未跑；`build/.ninja_log` 22:55；B9 未复核 | **T02-Windows** 交付 `windows_summary` 更新 + 39 test 结果 |
| 2 | **T04（R-SNAP-02/03/04 + B4）未完成** | doc17 §4.1 主链：T03 → T04 | 未开始 | T04 + T-06/T-07/T-08 先红后绿 |
| 3 | **T05（B6 生命周期 + C15 契约）未完成** | 主链；T08 依赖 T05 | 未开始 | T05 + T-11/T-12/T-LK-01/T-LK-06 |
| 4 | **T06（B2 消息头）未完成** | 主链；T07 依赖 T06 | 客户端 4 结构体仍在 `tcp_transport.h:51-76` | T06 |
| 5 | 00:47 修复的定向验证缺失（质量门） | doc17 T09/T05 测试清单 | T-LK-01/04、T-04/T-05 全缺 | T05/T09 补测（建议 T04 后立即补 T-LK-04） |
| 6 | G2 未签 | doc17 §5-G2 | T04+T05+T06 未完成 | T04/T05/T06 验收通过 |

> **注意**：这 6 条中**没有一条是"00:47 改动有错"**——Gate-A 已判 PASS；S4 NO-GO 是**流程/证据门禁**未到，
> 不是代码基线不可用。**不要因为 NO-GO 回滚 00:47 修复**（回滚会重新引入 SetMetrics ABBA / v2 安装竞态 / 重复 apply）。

### 11.3 条件性 GO 触发清单（全部满足即转为 GO）

1. **T02-Windows PASS**：Windows `cmake --build build -j8` 0 error；39 个可运行 test 全绿或登记 B9/POSIX 例外；
   `build/.ninja_log` 晚于 00:47 源码；`windows_summary.md` 更新。
2. **T04 PASS**：R-SNAP-02/03/04 + B4 修复完成，快照相关 target Windows+Linux 全绿，TSan 0，先红后绿记录齐全。
3. **T05 PASS**：`lifecycle_latch_`/状态枚举/幂等/`stopping_`/setter 策略 + C15-2/3/4 契约写入头文件；
   T-LK-01（SetMetrics 并发）、T-LK-06、T-11/T-12 绿。
4. **T06 PASS**：客户端 4 结构体迁 `raft_messages.h`，消费方 include 收尾，wire golden 不变，Windows+Linux 全量编译。
5. **G2 签** + **R1/R2/R3 基线 + patch** 落盘。
6. recompute：`R0b` 仍为唯一回滚点；T04 起每任务 `before/after` 基线（`R1_*`…）齐全。

达成后：**T07（S4a）GO**；T07 的验收按 doc17 §3 T07（全 target 编译、quick CI、TSan 12 target、人工 diff 审查）。

---

## 12. 下一步任务建议（按优先级/依赖）

| # | 任务 | 优先级 | 依赖 | 说明 / 验收 |
|---|---|---|---|---|
| N1 | **T02-Windows（新子任务）** | **P0** | 无（可立即并行；需 lead 允许触碰 Windows `build/`） | `cmake -S . -B build` 重配 → `cmake --build build -j8` → 跑 39 个可运行 test（`--gtest_brief=1`）→ 登记 B9 红测（`chunked_snapshot_test` 4/5）与 POSIX-only skip → 构建 3 工具；更新 `windows_summary.md`。**与 T17 错峰使用 `build/`**（或 T17 用 `build-b9/`） |
| N2 | **T04**（R-SNAP-02/03/04 + B4 + C6） | **P0** | Gate-A（本报告） | 按 doc17 T04 的 C1–C7；每项先红后绿；快照 target Windows+Linux；TSan snapshot 组 0；产出 `R1_before/after` + patch |
| N3 | **T05**（B6 + C15 + T-LK-01/06） | P0/P1 | T04（同文件串行） | `lifecycle_latch_`/状态枚举/幂等/stopping；文件头 C15-2/3/4；**T-LK-01（HTTP 先行 + 并发 scrape）必须包含**；`R2_*` |
| N4 | **T06**（B2 消息头） | P1 | T05 | 4 结构体迁 `raft_messages.h`；消费方 include；wire golden 不变；`R3_*` |
| N5 | **T07（S4a）** | P1（条件 GO 后） | N1–N4 + G2 | `RaftCore` 聚合；人工 diff 只允许 `raft_core_.` 前缀 + 声明移动；`R4a_*` |
| N6 | **00:47 修复的定向验证（建议并入 T05/T09）** | P1 | T04 后 | T-LK-04（并发 install/AE）、T-04/T-05（非幂等状态机重复 apply）、T-LK-05（快照标号/内容）；这些是 §3 审计结论的"行为级"证据 |
| N7 | **T17（Windows B9）** | P2 并行 | Gate-A（可立即开始） | 只改 `snapshot_store.cpp`/`file_util.cpp` 同步方式；与主链文件不相交；**必须与 N1 错峰用 `build/`** |
| N8 | **T16 文档回填（提前做一部分）** | P2 | 无 | doc15 §7.4 的 7 处过期、doc17 §8.3 的 5 处、`00_总纲` 索引补 12–18、`11` §4.2/§4.3、doc14 B8 → ✅；`raft_node.h:82-90` 注释 |
| N9 | **patches/ 目录 + 每任务基线** | P2 | T04 起 | `artifacts/rollback/patches/R1-C*.patch`；`R<n>_before/after` MANIFEST + SHA256 |
| N10 | T09/T14/S5 链 | P2 | T08 后 | 按 doc17 主链，本审计不改其规格；T14 的 R5 建议按 D7 纳入 |

**给 lead 的两个即时决策**：
1. 是否接受 **T02 Linux "条件性 PASS" + Windows 另行补证** 作为 G0 的替代口径；
2. 是否批准 **T02-Windows** 触碰 Windows `build/`（否则 S4 的 Windows 验收无法执行，T04/T07/T08 的 Windows 判据全部悬空）。

---

## 13. T03 验收记录

### 13.1 Gate 记录（doc17 §6.6 模板）

```text
Gate: G1（Gate-A，T03）        任务: T03        日期: 2026-11-27
执行人/角色: final-auditor     平台: Windows（文件层）+ WSL 证据复核（未重跑 CI）
命令: 见 §1.3 / 附录 B（git diff --no-index、sha256sum -c、python 复算、grep、lint_docs）
结果: PASS（Gate-A = GO；S4 入口 = NO-GO）
关键数字: R0b 226/226 OK；CI 5×4×38=760 binary runs / 209 case each / 0 fail；
          TSan 0；coverage 79.8%（4021–4023/5040）；6 个 P0 用例 20/20 二进制 PASSED
失败项: 无（T02 的 F1/F2 为已归因 flake；Windows 未跑见 A-01）
证据路径: docs/整合/18_Phase4终审.md；artifacts/ci/20261127_baseline/audit/
备注: S4 NO-GO 的阻塞为 T02-Windows + T04/T05/T06；不含"00:47 改动有错"
```

### 13.2 验收自检

| 项 | 结果 |
|---|---|
| 报告存在 | ✅ `docs/整合/18_Phase4终审.md` |
| 8 问齐全、带证据 | ✅ §2 |
| GO/条件性 GO/NO-GO 明确 | ✅ §11（Gate-A = GO；S4 = NO-GO） |
| 遗留 P0 为空（代码/行为） | ✅（P0 仅流程项 A-01/A-02，已映射） |
| 审核前后 12+ 核心源码 SHA 一致 | ✅ 14/14（§1.4、附录 A） |
| 证据缺口/假绿清单 | ✅ §5.4 |
| `lint_docs.sh` | ✅ 审计前 55 文件 PASS；本报告落盘后 56 文件 PASS |
| 只读（未写源码/CMake/build） | ✅ `find src test scripts tools -newermt` 为空；`build/.ninja_log` 未变 |

---

## 附录 A：核心源码 SHA256（审计开始 = 审计结束）

> 来源：`artifacts/ci/20261127_baseline/audit/source_sha256_audit_start.txt` / `..._end.txt`；
> `diff` 结果 `SOURCE_HASH_UNCHANGED=YES`。

```text
3c7922105b7e74ba6569090e1b8027423d9e4b31e9e0c27a8a6e35ae7eaf40c4  src/include/replication/tcp_transport.h
9f664909bf18412d027642cf35c41ae4cc5e0fad6deb693e40adf9c0d5bdb6bb  src/replication/tcp_transport.cpp
69b7ddc09cc72e401bfa4910681a006648a869c6bb93ae7f89c11d4933098517  src/include/replication/snapshot_service.h
d87b827ba16f97f696607cfc29f4e5030ec9e05fb7c473c2adf131c1a8cb5791  src/replication/snapshot_service.cpp
fa87a9a24487e837eecf28c973ad50f3505821daabb6183976a6cba0e80a90ac  src/include/replication/raft_node.h
7945c25447001c0bfed01941e0c6c4910243f73078835ddaec485f7e019f44d6  src/replication/raft_node.cpp
54f61c16afc447e34ec0c3d89e1e69e94d4212a52e6454d4e0a33ca0048e68f0  src/include/replication/raft_state.h
33c0b463ed4af7a6ee6a33e511d442f5a0c27f68b9a42cb47866dca39fa9b8b1  src/include/replication/state_machine_host.h
22eae658f0891f68d7049dcc019d5240fea06f4c46d6332e723b456a7651c818  src/replication/state_machine_host.cpp
dc3d2a301641c8b503558dc3bb7982c8b6d74af92404aaab622d0dfc4bbc1ab1  src/include/replication/raft_messages.h
7f1dfc741b0b0fff1e51d494ed9281520df46597951ae7f7c0bbfc90f73ea4ec  src/replication/snapshot_store.cpp
7f64fd55d7ff30183ae658c7316ce10b2d91f52e0aadaddcba37fc24713baeeb  src/replication/file_util.cpp
0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051  scripts/linux/ci.sh
1e2e98878909077b08657945cac89c29b3e76ac64de8a662a1038fce923f3b99  CMakeLists.txt
```

**复核用命令**（仓库根目录）：

```bash
sha256sum -c artifacts/ci/20261127_baseline/audit/source_sha256_audit_end.txt
# 14: OK
```

关键文档哈希（本轮未被修改，R0b 内有副本）：

```text
caaf43b361cabcee4f1b42caa416f41587159a0165dac5bf976f4847b269a592  docs/整合/14_Phase4已完模块审核.md
e703ae93dbe25d8b24b11043845593749295dd8213292146a8a8f1252499e39e  docs/整合/15_Raft锁序与线程契约.md
b6b6676181bd1a7664c0b5f22c0853274a4b3c967856cd4adb4805778cbef243  docs/整合/16_Phase1-4修改文件清单.md
743545961ee88c23f6be207cdb0afd6f6426eeee40c4650799ece7ff5561b0f9  docs/整合/17_Phase4后续执行计划.md
```

---

## 附录 B：命令与输出记录

> 全部在 `C:\Users\Administrator\Desktop\bustub-master`（Git Bash）执行；只读命令未改任何文件。

### B.1 改动重建（R0 → 当前）

```bash
git diff --no-index --no-color -- artifacts/rollback/R0_20261127/<file> <file>
git diff --no-index --numstat -- artifacts/rollback/R0_20261127/<file> <file>
# 结果：42/5、44/7、8/0、8/0（与 doc16 §1.3 一致）
```

### B.2 T01 R0b 复验

```bash
cd artifacts/rollback/R0b_20261127 && sha256sum -c SHA256SUMS
# 226 OK / 0 FAILED（audit/r0b_sha256_verify.log）
```

另有 `audit/audit_checks.log`（Python 复算 10 项：FILELIST↔workspace、CI sync↔workspace、numstat、
guard CMake、R0 cross、CI RESULT、20 组 gtest 计数、sanitizer grep、coverage 复算、mtime 检查）。

### B.3 CI 证据核验关键命令

```bash
# 每次运行的判定
grep -E "^RESULT:|^asan |^tsan |^online backup " artifacts/ci/20261127_baseline/runs/run*/ci_full_stdout.log
# TSan / ASan / UBSan 全量 grep（期望 0）
grep -rlE "WARNING: ThreadSanitizer" artifacts/ci/20261127_baseline/runs artifacts/ci/20261127_baseline/targeted
grep -rlE "ERROR: (Address|Leak|Memory)Sanitizer" artifacts/ci/20261127_baseline/runs artifacts/ci/20261127_baseline/targeted
grep -rlE "runtime error:" artifacts/ci/20261127_baseline/runs artifacts/ci/20261127_baseline/targeted
# 每 target 用例数（期望 38 文件 × 209 用例 × 4 构建 × 5 次）
# coverage 从 .info 独立复算（DA 行数/命中数）
```

### B.4 锁审计关键命令

```bash
grep -n "ApplyCommitted()" src/replication/tcp_transport.cpp          # 3 个调用点
grep -n "apply_mutex_\|apply_latch_" src/replication/tcp_transport.cpp src/include/replication/tcp_transport.h
grep -n "scoped_lock.*apply_" src/replication/tcp_transport.cpp        # 3 apply_latch_ + 1 apply_mutex_
sed -n '1455,1511p;1555,1568p;1628,1723p;2570,2679p' src/replication/tcp_transport.cpp
```

### B.5 文档 lint

```bash
python scripts/lint_docs.py --docs docs --root .     # [docs-lint] ok（55 文件 → 本报告后 56 文件）
```

---

## 附录 C：本审计产出的证据文件

| 路径（`artifacts/ci/20261127_baseline/audit/`） | 内容 |
|---|---|
| `gitdiff_R0_tcp_transport.h.patch` | R0 → 当前：`tcp_transport.h`（3 hunk） |
| `gitdiff_R0_tcp_transport.cpp.patch` | R0 → 当前：`tcp_transport.cpp`（4 hunk） |
| `gitdiff_R0_snapshot_service.h.patch` | R0 → 当前：`snapshot_service.h`（纯注释） |
| `gitdiff_R0_snapshot_service.cpp.patch` | R0 → 当前：`snapshot_service.cpp`（纯注释） |
| `source_sha256_audit_start.txt` / `source_sha256_audit_end.txt` | 14 个核心文件审计前后 SHA256（一致） |
| `r0b_sha256_verify.log` | R0b `sha256sum -c` 全量输出（226 OK） |
| `audit_checks.log` | 10 项独立复算结果（R0b/CI/guard/coverage/mtime…） |

> 说明：本目录属于 T03 写范围（任务卡允许 `artifacts/ci/…/audit/`），**不参与恢复**；回滚点仍是 `R0b_20261127/`。
> 早期用本机 WinuxCmd `diff` 生成的 4 个 patch 因 CRLF 渲染缺陷已删除，只保留 `git diff --no-index` 版本。

---

## 附录 D：结论速查（给 lead 的一页纸）

```text
T03 / Gate-A:  PASS（GO）—— 00:47 的 6 处改动全部在允许范围，4 处行为变化实现正确，无 P0
T01 / R0b:     PASS —— 226/226 SHA OK；工作区 drift=0；覆盖 doc16 §9 全部缺口；dry-run 通过
T02 / Linux:   条件性 PASS —— 4/6 全量 RESULT: PASS（2 次阶段 flake 已归因），TSan 0，coverage 79.8%
T02 / Windows: OPEN —— 未跑；build/.ninja_log 停在 11-26 22:55；G0 未闭合
源码不变量:     14/14 核心文件 SHA 审计前后一致；R0b / T02 同步基线 / 当前 三方一致
S4 入口:       NO-GO —— 阻塞：T02-Windows（G0）、T04、T05、T06（主链）；另建议补 T-LK-01/04/05
最早可开工:    T02-Windows、T04、T17（T17 只写 snapshot_store.*，与主链文件不相交）
禁止动作:      回滚 00:47 修复（会重引 SetMetrics ABBA / v2 安装竞态 / 重复 apply）；在审计未通过前改源码（已满足）
```
