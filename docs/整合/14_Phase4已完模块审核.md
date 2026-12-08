# 14 Phase 4 已完模块审核（P0 修复 / raft_messages.h / RaftState S1 / RaftNode S2）

> 审核时间：2026-11-26 22:43–23:05。审核对象：当前工作区源码（`tcp_transport.{h,cpp}`、`raft_state.h`、
> `raft_messages.h`、`raft_node.{h,cpp}`）与新增测试。
> 审核方式：**只读**——没有修改任何源文件（审核前后 10 个源码文件 SHA256 一致，见附录 B）；
> 为取得行为证据，重新生成了 `build/` 下的构建产物并运行了相关测试（§1.3）。
> 计划基线：[12_RaftNode拆分方案.md](12_RaftNode拆分方案.md)（下称 doc12）、
> [13_RaftNode风险审查.md](13_RaftNode风险审查.md)（下称 doc13）。
> 本文只给审核结论与证据，不包含任何代码修改。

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

> **对本文的直接影响**：本文是 S2 结束时（22:43–23:05）的审核，§0 第 6 条与 §7 的"不建议现在进 S4 / S5 不 GO"
> 是当时结论。其后 T04/T05/T06、T05T、BL 依次闭环，S4a/S4b、S5a–S5e、S6 全部执行（2026-11-27 16:21–18:32），
> 最终树 19:51 全量 CI PASS。S1/S2 的结构性结论（单一真相、纯函数等价、clamp 行为变化）仍成立；
> `raft_node.h` 的多数派公式注释已在 S4/S6 期间订正。

## 0. 结论（先看这 6 条）

1. **模块边界基本干净**：doc13 基线（21:30）之后只有 11 个文件变更，全部落在"P0 修复 / raft_messages.h / S1 / S2"四个模块的计划范围内，没有模块去改计划外文件（§2）。唯一需要注意的是 `tcp_transport.h` 被 4 个模块叠加修改，无法从 mtime 层面区分"谁的改动"，只能按内容归属。
2. **P0-1（higher-term 统一降级）覆盖了所有可观测的 higher-term 写路径**：doc13 §3.1 表内 8 条 + 表外 1 条（`Query(request.term)`），共 9 条全部调用 `StepDownLocked`（§3.1）。
   残留 **3 处不完整**：`on_higher_term` 仍 `(void)` 吞掉落盘失败；`adopt_leader` 失败时 `reply.term=0`；v1 `InstallSnapshot` 的 wire 格式里**没有 term 字段**，协议上无法降级（§3.2–3.4）。
3. **P0-2（日志 append + WAL 顺序）正确性成立**：leader 侧两处 `log_.Append`（Propose、no-op）都包进了新的 `log_append_latch_`，不改磁盘格式（doc13 方案 A）。
   但引入一个**新的性能副作用**：锁覆盖了阻塞式 `wal_writer_->Append`（阻塞到 fsync 完成），并发 Propose 被串行化，组提交的批合并收益丢失（§3.6）；且**没有任何回归测试**覆盖 P0-2。
4. **S1 单一真相基本达成**：`tcp_transport.{h,cpp}` 里 4 个旧字段 0 残留（验收 grep 无输出），读路径 77 次、写路径 23 次全部走 `RaftState`（§4.1）。
   仍有 1 个"依赖状态"没有统一收口：`current_term_committed_` 只被 `StepDownLocked` 清零，**不经过 `StepDownLocked` 的降级路径仍会残留 true**（R-INV-04，§4.2）。另外 `replicated_wal.h` 有第二套独立 Raft 状态（测试 harness，非本阶段范围）、`raft_node.h` 的 `state_` 尚未接线（S2 预期如此）。
5. **S2 纯函数在"正常输入"下与旧实现等价，但 `AdvanceCommitIndex` 的越界 clamp 是真实的行为变化，不是纯移动**：旧实现（生产仍在用）在 `candidate > LastIndex` 时会通过 `LogStore::TermAt` 越界读（UB），新函数 clamp 到 `LastIndex` 再提交。由于纯函数**没有接线**（`ReplicaServer::MajorityIndexLocked/AdvanceCommitLocked` 仍是旧实现），生产行为暂时没变，但形成了"两份实现 + 只有死代码带修复"的漂移（§5.3）。
6. **不建议现在进 S4**：S4a/4b 本身是机械字段/锁搬家，技术上可做；但 doc12 规定的前置 S3（13 个死快照字段 + 恒 0 指标 + 锁序文档）**未做**，S2 的"纯函数接线 / 客户端消息迁移"未完成，P0-2 性能取舍未拍板，P1 锁/线程/快照风险全部仍在，新测试也没进 CI。先清 §8 的 B1–B4、B6、B8（B5 需拍板，B7 留到 S5b 前）再进 S4a；**S5 明确不 GO**（§7）。

---

## 1. 审核对象、快照与证据

### 1.1 变更文件清单（mtime ≥ 2026-11-26 21:30，即 doc13 写完的时间）

| # | 文件 | mtime | 字节 | 归属模块（按内容判定） |
|---|---|---|---|---|
| 1 | `test/replica/raft_p0_regression_test.cpp` | 22:00:29 | 8281 | P0 修复（新增回归测试） |
| 2 | `src/include/replication/raft_messages.h` | 22:10:17 | 2423 | raft_messages.h（新增） |
| 3 | `src/include/replication/tcp_transport.h` | 22:28:14 | 26636 | 4 个模块叠加：删 8 个消息结构体 + 加 `log_append_latch_` + 删 4 个状态字段 |
| 4 | `src/include/replication/raft_state.h` | 22:28:34 | 2950 | RaftState S1（注释同步；语义未变，见 §2.3） |
| 5 | `src/replication/tcp_transport.cpp` | 22:29:36 | 125966 | 4 个模块叠加：P0-1/P0-2 接线 + S1 字段替换 |
| 6 | `src/include/replication/raft_node.h` | 22:39:10 | 7383 | RaftNode S2（新增） |
| 7 | `src/replication/raft_node.cpp` | 22:39:20 | 4848 | RaftNode S2（新增） |
| 8 | `src/replication/CMakeLists.txt` | 22:39:56 | 474 | RaftNode S2（加 `raft_node.cpp`） |
| 9 | `test/replica/raft_node_test.cpp` | 22:41:09 | 13679 | RaftNode S2（新增单测） |
| 10 | `docs/整合/12_RaftNode拆分方案.md` | 21:33:10 | 69957 | 计划基线（非代码） |
| 11 | `docs/整合/13_RaftNode风险审查.md` | 21:30:00 | 70195 | 计划基线（非代码） |

> 结论：**没有模块改到计划外文件**。`tcp_transport.h/.cpp` 是唯一被 4 个模块共同触碰的文件，
> 这是 doc12 §2.0"每步一个 commit"在无 git 仓库下的固有限制；如果后续补 R0 基线（§8-B8），
> 应按模块拆 commit 重新对账。

### 1.2 计划基线（本次审核的"应然"）

| 模块 | doc12 计划 | doc13 相关修法 |
|---|---|---|
| P0 修复 | 不是 doc12 的步骤，来自 doc13 §3.1 修法 + §5.4 R2/R3 | R2 `StepDownLocked`（R-INV-01/02/03/04）；R3 日志 append+WAL 原子化（R-INV-05 方案 A） |
| raft_messages.h | doc12 §2 步骤 2 移动清单：Raft RPC 8 个 + 客户端 RPC 4 个 → `raft_messages.h`；4 个消费方改 include | 对应 doc12 §4-R4"头文件循环依赖硬前置" |
| RaftState S1 | doc12 §2 步骤 1（删 4 字段、137 处机械替换、陷阱 1/2/3） | R-INV-03（P1） |
| RaftNode S2 | doc12 §2 步骤 2（骨架 + 3 个纯函数 + 单测 + CMake；原方法保留一行转发） | — |

### 1.3 本次实际运行的构建与测试（证据）

构建（MinGW / Ninja / RelWithDebInfo，`build/`）：

```powershell
# test/CMakeLists.txt:5 用 file(GLOB_RECURSE ...) 收集测试，新增测试文件必须重新 configure
cmake -S . -B build
ninja -C build raft_node_test raft_state_test raft_p0_regression_test        # 15 步，成功
ninja -C build election_test prevote_test multi_node_test durability_test symmetric_raft_test
ninja -C build metrics_test auth_test append_batch_test snapshot_test snapshot_state_test \
              compaction_test chunked_snapshot_test partition_test            # 16 步，成功
```

测试结果（Windows，逐条实跑）：

| 测试 | 结果 | 说明 |
|---|---|---|
| `raft_node_test` | **23/23 PASS**（`--gtest_shuffle --gtest_repeat=3` 也全过） | 8 MajorityIndex + 8 AdvanceCommitIndex + 4 ResetElectionDeadline + 3 骨架装配 |
| `raft_state_test` | **9/9 PASS** | StepDown / 快照 / 默认值 |
| `raft_p0_regression_test` | **2/2 PASS**（`--gtest_repeat=5` 全过） | leader 收到更高 term RequestVote 的降级断言；follower 兜底用例 |
| `election_test` | 4/4 PASS | 混合 ReplicatedWal harness + ReplicaServer |
| `durability_test` | 4/4 PASS | 含 `VotePersistsTermAndVoteBeforeReply`、`AppendEntriesTermIsPersisted`（P0-1 落盘语义回归） |
| `symmetric_raft_test` | 0 ran / 1 SKIP | `symmetric_raft_test.cpp:75` Windows 明确 skip |
| `prevote_test` | **0 tests on Windows** | `prevote_test.cpp:38` 整体 `#if !defined(_WIN32)` |
| `multi_node_test` | **0 tests on Windows** | `multi_node_test.cpp:32` 整体 `#if !defined(_WIN32)` |
| `auth_test` / `append_batch_test` | 0 tests on Windows | `auth_test.cpp:26`、`append_batch_test.cpp:38` 同样 POSIX-only |
| `metrics_test` / `snapshot_test` / `snapshot_state_test` / `compaction_test` / `partition_test` | 1 / 1 / 10 / 4 / 1 PASS | 与 P0/S1 相关的既有 ReplicaServer 路径 |
| `chunked_snapshot_test` | **1 PASS / 4 FAIL（Windows）** | 与本审核 4 个模块无关的既有 Windows 红测，根因已用独立探针定位（附录 C）：`SnapshotStore::SaveFromFile` 对只读句柄 `_commit` 失败。Linux 路径不受影响（`fsync` 对只读 fd 合法） |

**结论：P0/S1/S2 的 Windows 可执行证据充分（关键回归全绿），但 Windows 侧无法验证 `multi_node/prevote/symmetric`
（平台 guard），而这三类恰好是 P0-1 的原始受害场景。** Linux `ctest` + TSan 是必补证据（§8-B3）。

### 1.4 证据缺口（先说清楚再下结论）

1. **没有 git 仓库**（`git status` → `not a git repository`），也**没有 doc13 §5.4 R0 要求的回滚基线快照**
   （`artifacts/rollback/` 不存在）。因此本文的"diff 是否越界"不是逐行文本 diff，而是
   **mtime 清单 + 计划清单 + 当前代码语义比对**。无法证明"移动后的结构体字段与旧版逐字节相同"，
   也无法证明"某个 if 分支的顺序没被顺手改"。
2. 没有 Linux/WSL/TSan 环境，锁正确性只做了静态审查；Windows 也没有 ASan/Valgrind。
3. 未运行全量 33 个 CI target；只运行了与本审核模块相关的 16 个 target（见 §1.3）。

---

## 2. Q1：每个模块的 diff 是否越界

### 2.1 P0 修复（R-INV-01 / R-INV-05）

**计划范围**（doc13）：新增 `StepDownLocked(term, leader_id)`，语义 = `RaftState::StepDown` +
清 `current_term_committed_`、失效 lease、重置选举 deadline、落盘并返回结果；§3.1 表 1–7 都改为调它；
另按 R-INV-05 方案 A 新增 `log_append_latch_` 覆盖 leader 的 "`log_.Append` + `wal_writer_->Append`"。

**实际改动**（全部在计划内）：

| 改动 | 证据 |
|---|---|
| 新锁 `log_append_latch_` + 设计注释 | `tcp_transport.h:378-389` |
| `StepDownLocked` 声明/实现 | `tcp_transport.h:433-441`；`tcp_transport.cpp:2408-2431` |
| 9 个 term 观测点改调 `StepDownLocked` | `tcp_transport.cpp:1147, 1165, 1944, 2012, 2140, 2286, 2339, 2458, 2573` |
| Propose 的 append+WAL 临界区 | `tcp_transport.cpp:2191-2229` |
| no-op 的 append+WAL 临界区 | `tcp_transport.cpp:2036-2069` |
| 回归测试 | `test/replica/raft_p0_regression_test.cpp`（2 例） |

**判定：不越界。** 两处需要记录为"计划内的行为变化"（doc13 都要求过，但不是纯重构）：

1. `Vote()` / `Apply()` 在 hard-state 落盘失败时返回"不授权 / 不 ACK"（`tcp_transport.cpp:2458-2462`、
   `2573-2577`）。这是 doc13 R-INV-01 修法明确要求的安全语义，属**行为变化**，
   `durability_test` 4 例已通过，但 kill-9 用例在 Windows 上被跳过。
2. `Query(request.term)` 这条 higher-term 路径也走了 `StepDownLocked`（`tcp_transport.cpp:2284-2288`）。
   它在 doc13 §3.1 的 term 变更表里**没有被列出**（表的 8 行之外），属于审核中发现的"表外第 9 条"。
   改动方向正确（更高 term 的完整降级），但建议补进 doc13/doc12 的术语表和测试（§8-B3/B10）。

**计划内但未做的相关项**（不算越界，算未完成）：

- R-INV-06（no-op WAL 失败不回滚内存日志，doc13 §3.2）仍在：`tcp_transport.cpp:2066-2080` 失败分支只
  降级、不 `log_.TruncateFrom(noop_index)`；P0 fixer 碰了这个代码块但没修它（doc13 把它列为 P2）。
- P0-2 没有回归测试（doc13 §5.2 T-03 `ConcurrentProposeKeepsWalOrder` 不存在）。

### 2.2 raft_messages.h（doc12 步骤 2 的消息头）

**计划范围**：Raft RPC 8 个结构体 + 客户端 RPC 4 个（`ProposeRequest/Reply`、`QueryRequest/Reply`）→
新文件；`in_memory_raft_transport.h:11`、`faulty_raft_transport.h`、`snapshot_service.cpp:14`、
`client_transport.h:7` 改 include `raft_messages.h`。

**实际**：

| 检查项 | 结果 | 证据 |
|---|---|---|
| Raft RPC 8 个结构体迁移 | ✅ 完整（AppendEntries/RequestVote/Snapshot/SnapshotChunk 的 Req+Reply） | `raft_messages.h:23-91`；`tcp_transport.h:30` include 它；全仓库无重复定义 |
| 客户端 RPC 4 个结构体迁移 | ❌ 未迁，仍在 `tcp_transport.h:51-76` | — |
| `in_memory_raft_transport.h` 改 include | ❌ 仍 `#include "replication/tcp_transport.h"`（同时 include raft_transport.h） | `in_memory_raft_transport.h:10-11` |
| `snapshot_service.cpp` 改 include | ❌ 仍 `#include "replication/tcp_transport.h"`（该文件已不需要 ReplicaServer 类型） | `snapshot_service.cpp:14` |
| `client_transport.h` 改 include | ❌ 仍 include tcp_transport.h（原因：4 个客户端结构体没迁） | `client_transport.h:7` |
| `faulty_raft_transport.h` | ✅ 只 include `raft_transport.h`（前向声明足够） | `faulty_raft_transport.h:14` |

**判定：不越界，但只完成了一半，且没有在 doc/commit 里标注"部分完成"。**
好消息是 `raft_node.h` 自身已不 include `tcp_transport.h`（`raft_node.h:15-19`），所以 doc12 §4-R4
所说的"硬前置"对 **S4b（RaftNode 持有状态）已经够用**；但 doc12 §1.2 目标头文件要求 RaftNode
接口返回 `ProposeReply/QueryReply`，这两个类型必须在 **S5d 之前**落到 `raft_messages.h`（或独立
`replica_messages.h`），否则 RaftNode 头文件将被迫 include `tcp_transport.h`，循环依赖复发。
`snapshot_service.cpp` 那种"为了拿一个类型而 include 整个 ReplicaServer 头"的写法也应在本轮顺手清掉。

### 2.3 RaftState S1（单一真相）

**计划范围**：删 `role_/current_term_/voted_for_/leader_id_` 四个字段；137 处机械替换；注意 3 个陷阱
（`adopt_leader` 同任期不清票、`on_higher_term` 与 `AdoptLeader` 语义不同、`PersistHardStateLocked`
一次取快照）。**不移动方法、不改锁、不改线程。**

**实际与验收**（见 §4.1 详细证据）：旧字段 0 残留；写路径全部走 `RaftState`；3 个陷阱逐条核对通过；
`raft_state_test` 9/9 通过。`raft_state.h` 只有注释按"唯一真相"改写（`raft_state.h:16-23`），
`StepDown`（64-69）与 `SnapshotHardState`（51）语义与 doc12/doc13 引用一致。

**判定：不越界。** 唯一无法逐字证明的是 `raft_state.h` 是否只改了注释（无基线），
但该类被 9 个单测 + 全部调用点覆盖，语义风险很低。

**遗留（不是 S1 的越界，是 S1 的边界）**：`current_term_committed_` 不属于 `RaftState`，
其"term 变更时必须清零"的约束没有被 S1 收口（§4.2）。

### 2.4 RaftNode S2（骨架 + 纯函数）

**计划范围**（doc12 §2 步骤 2）：
- 新文件 `raft_node.h/.cpp` + `test/replica/raft_node_test.cpp` + `CMakeLists` 加 `raft_node.cpp`；
- 3 个纯函数（`MajorityIndexLocked`、`AdvanceCommitLocked`、`ResetElectionDeadlineLocked` 的随机区间）
  搬成静态方法，**原方法保留一行调用**；
- `raft_node.h` 不 include `tcp_transport.h` / `replicated_wal.h`；
- 单测覆盖 n=0/1/3/5、乱序、candidate 边界、deadline 区间/乱序/随机性。

**实际**：

| 检查项 | 结果 | 证据 |
|---|---|---|
| 新文件 + CMake | ✅ | `src/replication/CMakeLists.txt:5`；`raft_node.{h,cpp}` |
| `raft_node.h` 依赖隔离 | ✅ 只 include `log_store.h`/`raft_state.h`（+ chrono/vector），无 tcp_transport/replicated_wal | `raft_node.h:15-19`；文件头注释 60-65 |
| 3 个纯函数 | ✅ 实现 | `raft_node.cpp:69-117` |
| 单测 | ✅ 23 例，覆盖计划列出的全部边界 + 新增 clamp 用例 | `raft_node_test.cpp` |
| **原方法保留一行转发** | ❌ **没做**：生产代码仍保留旧实现，纯函数 0 调用方 | `tcp_transport.cpp:1816-1841`；全仓库 `RaftNode::` 只出现在 raft_node.cpp 与 raft_node_test.cpp |
| 纯移动原则 | ⚠️ **被两处防御性改动打破**：`AdvanceCommitIndex` 增加 candidate clamp；`ResetElectionDeadline` 对非法配置增加 clamp | `raft_node.cpp:89-91`、`113-115` |
| 骨架字段 | ⚠️ 只覆盖 `state_/log_/commit/last_applied/next/match/last_ack/deps`，缺 `persisted_index_/current_term_committed_/election_deadline_/lease_*` 等（S4 才需要，见 §5.5） | `raft_node.h:146-163` |

**判定：不越界（没碰生产行为），但 S2 只完成约 3/4**：
两项计划内工作未做（纯函数接线、客户端消息/消费方 include 迁移），另有两处"纯函数化时顺手加的防御"
必须被记录为**语义变化**而不是纯移动（§5.2–5.4）。

> 还有一条**构建系统注意点**：`test/CMakeLists.txt:5` 用 `file(GLOB_RECURSE ...)` 收集测试文件，
> 新增 `raft_node_test.cpp` / `raft_p0_regression_test.cpp` 后，增量构建不会自动出现 target，
> 必须重新 `cmake -S . -B <dir>`（本次已实测）。CI 是干净构建所以没问题，但 S4/S6 的
> "本地增量构建 → 跑新 target"流程要注意。

---

## 3. Q2：P0 修复是否覆盖所有 higher-term 路径

### 3.1 P0-1 覆盖矩阵（全部可观测的 higher-term 入口）

`StepDownLocked` 实现：`tcp_transport.cpp:2408-2431`（`raft_state_.StepDown` + 清
`current_term_committed_` + `InvalidateLeaseLocked` + `ResetElectionDeadlineLocked` +
`PersistHardStateLocked` 并返回结果）。

| # | 路径/场景 | 位置 | 是否走 `StepDownLocked` | 备注 |
|---|---|---|---|---|
| 1 | 收到更高 term RequestVote（正式投票） | `tcp_transport.cpp:2454-2462` | ✅ | P0 原始缺陷；返回 false 就不给票 |
| 2 | 收到更高 term AppendEntries | `tcp_transport.cpp:2570-2577` | ✅ | 落盘失败直接回失败，不截断/追加 |
| 3 | AE 回复更高 term（ReplicateOnce） | `tcp_transport.cpp:2137-2142` | ✅ | 立即退位并结束本轮 |
| 4 | ReadIndex 心跳回复更高 term（Query） | `tcp_transport.cpp:2334-2344` | ✅ | 读失败返回 |
| 5 | PreVote 回复更高 term（StartElection 阶段 1） | `tcp_transport.cpp:1939-1954` | ✅ | 仅 `reply.term > current` 时 |
| 6 | 正式投票回复更高 term（StartElection 阶段 2） | `tcp_transport.cpp:2008-2019` | ✅ | — |
| 7 | 快照块回复更高 term（`on_higher_term` 回调） | `tcp_transport.cpp:1143-1149`；调用点 `snapshot_service.cpp:188-193` | ✅ 调用，但 **`(void)` 吞掉落盘结果** | §3.2 残留 A |
| 8 | 分块安装收到更高 term（`adopt_leader` 回调） | `tcp_transport.cpp:1158-1173`；调用点 `snapshot_service.cpp:242` | ✅ 调用；失败时 `reply.term=0` | §3.3 残留 B（R-SNAP-02） |
| 9 | **客户端 Query 携带更高 term** | `tcp_transport.cpp:2284-2288` | ✅ | **doc13 表外第 9 条**；旧实现只抬 term/清票，现在完整降级 |
| 10 | PreVote 请求更高 term | `tcp_transport.cpp:2437-2448` | 故意不改状态 | PreVote 语义正确（不抬 term/不记票） |
| 11 | v1 `InstallSnapshot` 收到更高 term | `raft_messages.h:57-62`（`SnapshotRequest` 无 term） | **协议上不存在** | §3.4 协议缺口；`TcpTransport::InstallSnapshot` 无法携带 term |

**判定：可观测的 higher-term 写路径 100% 已收口（9/9）；但"收口"不等于"处理完整"**，仍有 3 处残留。

### 3.2 残留 A：`on_higher_term` 吞掉落盘失败（P1）

- `SnapshotContext::on_higher_term` 类型是 `std::function<void(int)>`（`snapshot_service.h:32`），
  实现里 `(void)StepDownLocked(term, -1)`（`tcp_transport.cpp:1147`）。
- 后果：快照发送线程在收到 follower 的更高 term 回复时，内存已降级（role/term/vote/lease/committed
  都正确收口），但 hard state 没落盘。进程崩溃重启后节点会回到旧 term——由于它没有在更高 term 里
  授权投票或提交，安全性未必破坏，但违反 doc13 §4.1"失败不许静默"的契约，也无法告警/重试。
- **修法**：把回调改成 `std::function<bool(int)>`（doc13 §4.4 已建议 `OnHigherTermFromPeer -> bool`），
  `SendToPeer` 对 false 记 `persist_errors` 并让本轮发送失败；S4 迁移 RaftNode 时一并做。

### 3.3 残留 B：`adopt_leader` 失败时 `reply.term=0`（P2，R-SNAP-02）

`SnapshotService::InstallChunk` 在 `adopt_leader` 返回 false 时直接 `return reply`
（`snapshot_service.cpp:242-244`），而 `reply.term` 在下一行才赋值（245）→ 发送方拿到 term=0，
学不到 follower 的真实更高 term，只能靠超时/重试。doc13 R-SNAP-02 已记录，仍未修。

### 3.4 协议缺口：v1 `InstallSnapshot` 无 term

`SnapshotRequest` 只有 `last_index/last_term/entries`（`raft_messages.h:57-62`），
所以 v1 全量快照安装路径（`tcp_transport.cpp:1538-1594`）**无法像 AE/Vote 那样识别更高 term**。
现状是 v1 只在历史兼容路径使用（leader 侧主路径已是 chunked），因此列为**协议缺口/记录项**，
不属于 P0-1 的代码遗漏；但 S5b 迁 v1 路径时必须在文档里写清"v1 安装不能作为 term 传播通道"。

### 3.5 同 term 降级：R-INV-04 仍在（不是 P0-1 范围，但与之相邻）

P0-1 只收口"更高 term"的降级；**同 term 的降级路径仍是手写**，因此 `current_term_committed_`
在这些路径上不会被清零：

| 路径 | 位置 | 是否清 `current_term_committed_` |
|---|---|---|
| CheckQuorum 超时退位 | `tcp_transport.cpp:1866-1875` | ❌ |
| PreVote 回复同 term 退位 | `tcp_transport.cpp:1945-1950` | ❌ |
| PreVote 无多数派 | `tcp_transport.cpp:1957-1966` | ❌ |
| 正式投票无多数派 | `tcp_transport.cpp:2023-2031` | ❌ |
| 正式选举 hard-state 落盘失败 | `tcp_transport.cpp:1982-1986` | ❌（此时 term 已 +1） |
| no-op 落盘失败 | `tcp_transport.cpp:2070-2080` | ❌ |
| 同 term AE 让 leader 退位 | `tcp_transport.cpp:2581-2584` | ❌ |
| 公开 getter | `tcp_transport.cpp:1513-1521` | 无 `role == LEADER` 保护 |

后果：`CurrentTermCommitted()` 在 follower/candidate 上可能返回 true（doc13 R-INV-04 原判）；
`LeaseValid()` 有 `role == LEADER` 保护（`1764-1768`）所以不会误用 lease，`Query` 也先查 role
（`2289-2295`）——**不构成当前安全性缺陷，但作为 S4 迁移后的契约是脏的**。
建议 S4 时抽 `BecomeFollowerLocked(leader_id)` 统一所有"非 higher-term 降级"，或给 getter 加
`role == LEADER` 条件（doc13 已建议，未做）。

### 3.6 P0-2：覆盖正确，但有两个副作用

**覆盖检查**：leader 侧只有两处"改 `log_` + 写 WAL"的配对，全部在 `log_append_latch_` 内：

| leader 路径 | log_.Append | WAL 入队 | 是否同临界区 |
|---|---|---|---|
| Propose | `tcp_transport.cpp:2212` | `2217` | ✅ `2197` 加锁 |
| 当选 no-op | `tcp_transport.cpp:2059` | `2066` | ✅ `2040` 加锁 |

follower 侧 `Apply()`（`2612-2641`）由 `apply_latch_` 串行，与 leader 路径不共享同一把锁——
doc13 方案 A 明确要求拆成两把，这是设计意图；只有当"同 term 双 leader"（P0-1 修好后不应存在）
或"节点同时作为 leader 写 + 收到同 term AE 截断"时才可能交错，属于理论窗口（§6.2-N7）。

**副作用 1（性能，P1）：`log_append_latch_` 覆盖了阻塞式 fsync。**
`wal_writer_->Append` 内部 `Submit` 会阻塞到 IO 线程把该批落盘（`wal_writer.cpp:63-73`、`75-97`），
而 `log_append_latch_` 在 `Append` 返回后才释放（`tcp_transport.cpp:2196-2229`）。
因此并发 Propose 被**完全串行化**：第二个 Propose 在第一个 fsync 完成前连 WAL 队列都进不去，
组提交（`wal_writer.h:32-45` 设计目标"并发越高合并越多"）退化为"每条约一次 fsync"。
这是为正确性付出的代价，但必须作为**已知取舍**记录并在 S5d 迁移 Propose 前拍板：
- 方案 A（现状）：正确，吞吐有损；
- 方案 B（doc13 建议的长期解）：WAL 记录加 index（换 magic/version、兼容旧格式），恢复时校验/重排，
  这样才能把锁范围收窄到"append + 入队"而不等 fsync。

**副作用 2（测试，P1）：P0-2 没有任何回归测试。** doc13 §5.2 的 T-03
（`ConcurrentProposeKeepsWalOrder`，多线程 Propose + 重启恢复对账）不存在；
新加的 `raft_p0_regression_test` 只覆盖 P0-1 的两条路径。

---

## 4. Q3：S1 是否还有旧字段 / 影子状态

### 4.1 已达成证据

doc12 §2 步骤 1 的验收信号（`grep 'current_term_|voted_for_|leader_id_|\brole_\b'` 结果只剩 `raft_state_`）：

```text
$ grep -nE '\b(current_term_|voted_for_|leader_id_|role_)\b' \
       src/replication/tcp_transport.cpp src/include/replication/tcp_transport.h
（无输出）
```

`raft_state_` 的读写分布（`tcp_transport.cpp`）：

```text
读：CurrentTerm 50、LeaderId 10、RoleValue 13、VotedFor 3、SnapshotHardState 1
写：SetRole 10、SetCurrentTerm 2、SetVotedFor 4、SetLeaderId 6、StepDown 1（另有 1 处注释提及）
```

- 写点逐条核对：`SetRole` 的 10 处、`SetCurrentTerm` 的 2 处（`LoadHardState` 1411、`StartElection` 1977）、
  `SetVotedFor` 4 处、`SetLeaderId` 6 处，**全部在持有 `latch_` 的临界区内**；
- `SnapshotHardState()` 只在 `PersistHardStateLocked`（`2392-2406`）里用一次，符合 doc12 陷阱 3；
- doc12 陷阱 1/2：`adopt_leader` 同任期分支只改 role/leader、不清票（`1167-1172`）；
  `on_higher_term` 传 leader=-1，`adopt_leader` 传真实 leader（`1147` vs `1165`）——语义区分保留 ✅；
- `raft_state_test` 9/9 通过（含 StepDown 清票、快照只读、默认值）。

### 4.2 仍存在的"非 RaftState 状态"清单（按是否影子分级）

| 状态 | 位置 | 性质 | 判定 |
|---|---|---|---|
| `current_term_committed_` | `tcp_transport.h:490`；读写 `cpp:1518-1521/1766/1839/2046/2293/2366/2427` | **派生状态**（term 是否已提交过） | ⚠️ **未完全收口**：只有 `StepDownLocked`/当选/`AdvanceCommitLocked` 会置位/清零；§3.5 的 7 条降级路径会残留 true。建议 S4 与 `RaftState` 一起放进 `RaftCore`，并给 getter 加 role 条件 |
| `lease_term_/lease_expiry_` | `tcp_transport.h:495-496` | 派生状态（lease 用） | ⚠️ 依赖 `StepDownLocked`/`InvalidateLeaseLocked` 清理；`Vote` 更高 term 路径现在会清 ✅；其余手写降级路径也会调 `InvalidateLeaseLocked`（§3.5 表里各处都有），暂无安全问题 |
| `ReplicatedWal::ReplicaState` | `replicated_wal.h:71-84`（`current_term/voted_for/role/leader` + `LogStore`） | **第二套 Raft 实现**（测试 harness） | ✅ 不在 S1 范围（S1 只针对 `ReplicaServer`），但它是"术语上的第二真相"：S4 后项目里会有 3 套 term/vote（`RaftState`、harness `ReplicaState`、`HardState` 磁盘副本）。建议在 S4 文档里显式声明范围，避免以后误把 harness 状态当生产状态 |
| `RaftNode::state_`（`raft_node.h:148`） | S2 骨架 | 新类自有 `RaftState`，**尚未接线** | ✅ S2 预期；S4b 之后它就是唯一真相的宿主。注意当前 `ReplicaServer::raft_state_`（`h:480`）与它是两块不同内存，S4 之前不要混用 |
| `HardState`（磁盘） | `hard_state.h`；`PersistHardStateLocked` | 持久化副本 | ✅ 不是影子（Figure 2 要求落盘） |
| `ReplicaStats.term/leader_id/role` | `tcp_transport.h:167-179`；`cpp:2504-2519` | 一次性观测快照 | ✅ 可接受的返回值拷贝（同一临界区内取） |

### 4.3 结论

**S1 对 `ReplicaServer` 的四个字段做到了"唯一真相"，但"单一真相"的边界没有覆盖派生状态
`current_term_committed_` 与非 Raft 锁路径的降级。** 这不算 S1 越界，但如果 S4 只搬 `RaftState`
而不顺手统一降级路径，`RaftCore` 里会同时出现"新收口的 `StepDownLocked`"和 7 条手写降级路径，
以后仍然难判断 `CurrentTermCommitted()` 的可信性。建议把 §3.5 的 7 条路径并入 S4a 的机械替换清单
（纯替换、行为不变，只是统一到一个 helper）。

---

## 5. Q4：S2 纯函数语义是否与旧实现一致

### 5.1 方法

旧实现的"权威副本"仍在生产代码里（因为没接线）：
`ReplicaServer::MajorityIndexLocked`（`tcp_transport.cpp:1816-1828`）、
`AdvanceCommitLocked`（`1830-1841`）、`ResetElectionDeadlineLocked`（`1803-1814`）。
把新纯函数与这三个函数逐分支比对，并单独分析边界输入。

### 5.2 `MajorityIndex`：正常输入等价，注释有 1 处错误

| 项 | 旧 `MajorityIndexLocked` | 新 `RaftNode::MajorityIndex` | 等价性 |
|---|---|---|---|
| n 的来源 | `cluster_ports_.size()` | `match_index.size()` | 调用方保证两容器同尺寸时等价；`SetClusterPorts`（`1718-1731`）总是同时 assign，故生产路径等价 |
| self 值 | `log_.LastIndex()` | `self_last_index` 参数 | 等价（传 `log_.LastIndex()` 时） |
| n==0 | 返回 `log_.LastIndex()` | 返回 `self_last_index` | 等价 |
| 排序/取位 | 降序取 `matches[n/2]` | 同 | 等价（测试 `raft_node_test.cpp:71-116` 覆盖 n=0/1/3/4/5/乱序/非 0 号节点） |

**唯一问题（P3，文档级）**：`raft_node.h:84-86` 注释写"有 `n - n/2 = ceil(n/2)` 个节点 >= 它"，
对**偶数 n 是错的**：n=4 时降序第 2 个（0-based）左侧有 3 个元素 >= 它（`n/2+1`），不是 2。
代码本身正确（`raft_node_test.cpp:106-110` 的 n=4 用例就是按"第 3 大"断言的），只是注释会误导后续维护者，
建议 S4 时改掉。

### 5.3 `AdvanceCommitIndex`：正常输入等价，越界 clamp 是真实行为变化

**旧实现**（生产仍在用，`tcp_transport.cpp:1830-1841`）：

```cpp
const int candidate = MajorityIndexLocked();
for (int index = candidate; index > commit_index_; --index) {
  if (log_.TermAt(index) == raft_state_.CurrentTerm()) { commit_index_ = index; break; }
}
if (commit_index_ > log_.BaseIndex() && log_.TermAt(commit_index_) == raft_state_.CurrentTerm()) {
  current_term_committed_ = true;
}
```

**新实现**（`raft_node.cpp:86-102`）：

```cpp
const int scan_from = std::min(candidate, log.LastIndex());   // ← 新增 clamp
for (int index = scan_from; index > progress.commit_index; --index) { ... }
if (progress.commit_index > log.BaseIndex() && log.TermAt(progress.commit_index) == current_term) {
  progress.current_term_committed = true;
}
```

| 输入 | 旧行为 | 新行为 | 是否等价 |
|---|---|---|---|
| `candidate <= LastIndex`（正常） | 从 candidate 向下扫 | 从 candidate 向下扫 | ✅ 逐分支等价（含 candidate<commit、commit==base、只置真不清零） |
| `candidate > LastIndex`（异常） | 第一次 `TermAt(candidate)` 就越界：`LogStore::TermAt` 对 `index > LastIndex()` 直接 `entries_[index-base-1]`（`log_store.h:56-64`，无 bounds check）→ **UB（可能崩/读到垃圾 term）** | clamp 到 `LastIndex` 后正常扫描，可能把 commit 推到 `LastIndex`（若其 term==current）并置 `current_term_committed_` | ❌ **行为变化（防御性修复）** |

**可达性**：`candidate` 来自 `MajorityIndexLocked`，而其中 self 值恒为 `log_.LastIndex()`，
所以 `candidate > LastIndex()` 要求"至少 n/2+1 个 peer 的 `match_index_` 大于 leader 自身末尾"（即多数派中除自己以外全部超过自己末尾）。
标准 Raft 下不可达（leader 的日志包含所有已提交条目，且 follower 回包应是 `prev_log_index+entries.size()`
——但当前实现回的是 follower 自己的 `log_.LastIndex()`，见 `Apply()` `tcp_transport.cpp:2662`，
所以理论上有"follower 有更长未提交尾巴"的路径；doc13 R-INV-07 判定为"大概率不可达，但一旦其他不变量
被破坏就是内存越界"）。因此：
- **不能把它宣传为"纯重构/零行为变化"**：它是 R-INV-07 的防御性修复。doc12 §2.0 的"纯移动原则"要求
  这类改动单独一个 commit 并写明"行为变化"，当前只有一个 `raft_node.cpp` 新文件，没法区分。
- 测试 `raft_node_test.cpp:182-187` 明确了 clamp 后的期望（commit=2），这个测试实际上把"新语义"固定了；
  如果 S4 决定不采用 clamp（改为 assert 或 min(candidate, persisted_index)），测试要同步改。

**附加发现（P3，防御不完整）**：clamp 只夹了 `candidate`，第二段用的是 `progress.commit_index` 输入的旧 commit；
如果调用方传入 `progress.commit_index > LastIndex()`（例如日志被意外截断到 commit 之前），
`log.TermAt(progress.commit_index)` 仍会越界。当前生产不变式保证 commit<=LastIndex，所以只是纯函数的
"契约不完整"；接线时应加 `assert` 或一并夹取。

**未接线导致的问题（P1，最重要）**：
1. 生产仍走旧实现，所以 R-INV-07 的越界缺陷**没有被修**（只是多了一份带修复的死代码）；
2. 两份实现对"candidate 越界"行为不同（UB vs clamp），S4/S5 谁接线、接哪份，必须先拍板；
3. `raft_node_test` 只测纯函数，给人一种"这个风险已经修了"的错觉——这正是 doc13 §5.5 说的"假绿"。

### 5.4 `ResetElectionDeadline`：合法配置等价，非法配置从 UB 变为钳制

| 项 | 旧 | 新 | 说明 |
|---|---|---|---|
| 区间 | `[timeout + id*47, 2*timeout + id*47]` | 同 | 等价 |
| RNG | `thread_local mt19937`，seed = steady_clock + random_device | 同 | **但两份实现各自持有独立的 thread_local RNG**：接线后随机数序列不会逐位相同（统计分布相同）。doc12 R9 警告"时序常量不可顺手整理"，接线时要把 `multi_node_test.LeaderNoopCommitsBeforeRead` 这类时序敏感用例压测（10 次） |
| `now` | 函数内部取 `steady_clock::now()` | 参数传入 | 调用方传 `now()` 时等价 |
| 非法配置 | `timeout<=0` 会让 `uniform_int_distribution(low>high)` 变成 UB；`id<0`（实际不可能）区间反向 | `max(1, timeout)` / `max(0, node_id)` 钳制 | ❌ 行为变化（防御性）；`raft_node_test.cpp:241-247` 已固定新语义 |

### 5.5 骨架语义与旧实现的差异（不是 bug，是 S4 的迁移清单）

| 项 | 旧 `ReplicaServer` | 新 `RaftNode` | 影响 |
|---|---|---|---|
| 构造 | `ReplicaServer(int id,int port)` | `RaftNode(LogStore&, RaftDeps)` | S4b 要改成 `RaftConfig + 内部持有 LogStore`（doc12 S4a 的 `RaftCore` 草图是 `LogStore log_` 值成员）；当前 S2 的引用成员是过渡态，S4a 必须替换 |
| `SetClusterSize` | `SetClusterPorts` 还会：`InvalidateLeaseLocked`、`election_deadline_ = now+timeout`、resize 4 个快照死向量（`1718-1731`） | 只 assign `next/match/last_ack`（`raft_node.cpp:57-63`） | ⚠️ **S4 接线陷阱**：如果机械把 `SetClusterPorts` 换成 `raft_node_->SetClusterSize()`，会丢 lease 失效与 deadline 初始化行为 |
| `RaftDeps` | — | 只有 `wal_storage/hard_state/state_machine_host` 三个指针 | doc12 目标 `RaftDeps` 还要 `transport/wal_writer/snapshot_file/snapshot_service`；S4/S5 需扩展，当前子集不构成错误 |
| `CommitAdvance` | 无（直接读写成员） | 新结构体，输入输出分离 | 语义与旧两字段一致；doc12 计划里的名字是 `ComputeCommitAdvance`，实现名不同（记录即可） |
| `current_term_committed_` 等 | 成员 | 无 | S4a `RaftCore` 需要补齐（doc12 S4a 草图 `commit_index_/last_applied_/persisted_index_/current_term_committed_`…） |

### 5.6 Q4 结论

| 纯函数 | 正常输入 | 边界/异常输入 | 是否可直接接线 |
|---|---|---|---|
| `MajorityIndex` | 等价 | 契约依赖 `node_id ∈ [0,n)`、`match_index.size()==n`（旧实现同样依赖 `id_<n`） | ✅ 可直接接线；同时修注释（§5.2） |
| `AdvanceCommitIndex` | 等价 | **candidate>LastIndex 时旧=UB、新=clamp**；progress.commit_index 未防御 | ⚠️ 可接线，但必须作为"R-INV-07 行为变化"单独记录/评审，并决定 clamp 语义 |
| `ResetElectionDeadline` | 等价（分布） | 非法配置旧=UB、新=钳制；RNG 流不逐位相同 | ✅ 可接线；接后压测时序敏感用例 |

---

## 6. Q5：锁顺序 / 线程 / 快照风险是否仍在

### 6.1 当前锁清单与锁序（静态审查）

| 锁 | 位置 | 保护 |
|---|---|---|
| `latch_` | `tcp_transport.h:369` | Raft 状态、`log_`、commit/apply、next/match/last_ack、lease、`RaftState` |
| `apply_latch_` | `tcp_transport.h:377` | follower 整条 AppendEntries（log 变更 + WAL 落盘顺序）+ v1 InstallSnapshot |
| **`log_append_latch_`（新）** | `tcp_transport.h:389` | leader 的 `log_.Append + wal_writer_->Append`（Propose / no-op） |
| `snapshot_send_latch_/stage_latch_/take_latch_` | `tcp_transport.h:419/426/428`；`snapshot_service.h:86-91` 有同名副本 | 快照发送/接收/序列化 |
| `StateMachineHost::latch_` | `state_machine_host.h:41` | 状态机 Apply/Query/Serialize |

**实际观测到的获取顺序**：

```text
L0: { apply_latch_, log_append_latch_, SnapshotService::take_latch_/stage_latch_/send_latch_ }  // 互不嵌套
L1: ReplicaServer::latch_
L2: StateMachineHost::latch_（叶子）
允许 L0 → L1 → L2；禁止 L1 → L0。
```

新锁的获取顺序核对（全文件仅 2 个获取点）：

- `Propose`：`log_append_latch_`（`2197`）→ `latch_`（`2199`）→ 释放 `latch_` → 在 `log_append_latch_` 内做 WAL（`2217`）；
- `StartElection` no-op：`log_append_latch_`（`2040`）→ `latch_`（`2042`）→ 释放 `latch_` → WAL（`2066`）。
- 全文件搜索**没有**任何 `latch_` → `log_append_latch_` 的反向获取；`apply_latch_` 与 `log_append_latch_`
  也从不嵌套。**当前没有形成死锁环**（静态审查结论；Windows 无 TSan，Linux TSan 未跑）。

### 6.2 P0 修复引入的新风险（必须写进 S4 的锁序契约）

| ID | 风险 | 证据 | 级别 |
|---|---|---|---|
| N1 | `log_append_latch_` 跨越阻塞 fsync → 并发 Propose 串行、组提交退化；`Shutdown` 时 Propose 线程等待时间变长 | `cpp:2196-2229`；`wal_writer.cpp:63-73`（Submit 无超时等待 done） | P1（性能/时延） |
| N2 | 新锁序未文档化：`log_append_latch_ → latch_` 只存在于两个函数体，`tcp_transport.h:378-389` 只写了"不能复用 apply_latch_"，没写与 `latch_` 的先后 | `tcp_transport.h:378-389` | P1（S4 迁移头号死锁源） |
| N3 | `StepDownLocked` 是"先改内存、后落盘、失败返回 false"，调用方必须检查；`on_higher_term` 用 `(void)` 忽略 | `cpp:2425-2431`、`1147` | P1（契约） |
| N4 | 更高 term 的 `Apply` 会重置两次选举 deadline（`StepDownLocked` 内一次 + `Apply` 公共段 `2584` 一次）；授予投票路径同样（`2458` + `2485`）。与旧实现"一次"有微差异 | `cpp:2573/2584`、`2458/2485` | P3（仅随机值多抽一次） |
| N5 | `StepDownLocked` 内部没有 `assert(term > current)`，未来误用在同/低 term 会清票（Raft 安全性） | `cpp:2425-2431` | P2（防御） |
| N6 | `Query(request.term)` 让客户端可携带更高 term 触发 leader 退位（旧实现也会抬 term，只是不降级；现在降级更彻底） | `cpp:2284-2288` | P3（可用性/滥用面，记录） |
| N7 | P0-2 只覆盖 leader 域；`Apply()`（follower 域）的 `log_.Append + WAL` 仍只受 `apply_latch_` 保护。正常 Raft 下两域不会并发写同一日志；只有"同 term 双 leader"或"leader 收到同 term AE 截断"的理论窗口 | `cpp:2558-2641`、`2197` | P3（理论窗口，P0-1 修好后应不可达） |

### 6.3 doc13 风险状态总表（相对 doc13 写完时）

| 状态 | 风险 ID | 说明 |
|---|---|---|
| ✅ 已修 | R-INV-01（P0）、R-INV-05（P0 正确性）、R-INV-02（P1）、R-INV-03（P1） | 分别由 `StepDownLocked`、`log_append_latch_`、S1 完成 |
| ⚠️ 部分 | **R-INV-04（P2）**：`StepDownLocked` 路径已清 `current_term_committed_`，但 §3.5 的 7 条手写降级路径不清、getter 无 role 保护 | 不是 P0 范围，但 S4 应一起收口 |
| ⚠️ 部分 | **R-LK-06（P1）**：leader 侧 append+WAL 已被 `log_append_latch_` 保护；follower 侧的 `Apply` 仍只受 `apply_latch_`（设计如此），跨域窗口只在 N7 的理论场景 | 记录 |
| ❌ 仍开放 | R-INV-06/07/08/09/10/11/12/13/14/15/16/17 | 其中 R-INV-07 的 clamp 只在死代码里（§5.3）；R-INV-08/09、R-SNAP-10 与 Apply/commit 串行化相关，S5b 前必须修 |
| ❌ 仍开放 | R-LK-01（锁层级文档化）、R-LK-02（13 死字段+恒 0 指标）、R-LK-03（`SetMetrics` ABBA）、R-LK-04（`latch_` 内 fsync）、R-LK-05（运行期 setter UAF）、R-LK-07（apply/快照互斥） | R-LK-02/03 属 doc12 S3/R1；ABBA 证据：`tcp_transport.cpp:1661-1691` 持 `latch_` 注册 gauge，`metrics.cpp:83-84` Render 持 registry 锁调 gauge → 反向取 `latch_` |
| ❌ 仍开放 | R-SNAP-01/02/03/04/05/06/07/08/09/10 | 证据：`snapshot_service.cpp:242`（adopt 无锁前置）、`302/307`（先 publish 再 Restore）、`324-326`（持 stage 锁调 `install_base` → `latch_` + WAL reset）、`cpp:1178-1190`（install_base 无条件回退 commit/last_applied、忽略 WAL reset 返回值） |
| ❌ 仍开放 | R-TH-01/02/03/04/05/06/07/08 | 证据：`StartRaft/StopRaft` 无锁（`cpp:1770-1783`）、`Start()` 不可重入（`1210-1241`）、`Shutdown` 不设 stopping 标志（`1785-1791`）、`SetMetrics`/setter 生命周期 |
| 📌 按计划不改 | R13（两套快照安装互斥不一致） | doc12 §6-1 明确留到 Phase 6 |

### 6.4 快照/线程仍是 S4/S5 的硬阻塞项（与本轮模块无冲突，但不能忘）

- **R-SNAP-01（P1，可升 P0）**：`InstallSnapshotChunk` → `SnapshotService::InstallChunk` 整条路径
  不碰 `apply_latch_`（`tcp_transport.cpp:1534-1536`；`snapshot_service.cpp:236-344`）；
  `install_base` 无条件 `commit_index_ = index; last_applied_ = index`（`1178-1190`），
  可与并发 `Apply()` 交错造成提交点回退 + 重复 apply + follower `match` 虚高。
  S4 把 `install_base` 回调搬进 RaftNode 时，这条是**头号死锁/UAF 来源**（doc13 R-SNAP-07）。
- **R-SNAP-04（P1）**：先 `store_->SaveFromFile`（publish）再 `host_->Restore`（`snapshot_service.cpp:302-323`），
  Restore 失败会留下"已发布但未安装"的半安装快照。
- **R-SNAP-10 / R-INV-08（P1）**：`TakeSnapshot` 先读 `last_applied` 再序列化（`snapshot_service.cpp:27-47`），
  `ApplyCommitted` 三段结构没有 `apply_mutex_`（`tcp_transport.cpp:1450-1474`）→ 快照标号可能落后于内容、重复 apply。
- **R-TH-01/02/07**：线程所有权在 S4b 会从 `ReplicaServer` 换到 `RaftNode`；当前 `raft_thread_` 没有锁、
  `StartRaft/StopRaft` 不可并发/不可重入、依赖对象析构顺序靠调用者自觉——**搬家会把隐式契约变成结构性契约**，
  必须在 S4b 的 commit 边界内先补 `lifecycle_latch_`/幂等语义。

### 6.5 Q5 结论

**doc13 的 P1/P2 锁/线程/快照风险基本全部仍在**：本轮只修了 P0 的两条（并顺带修了 R-INV-02/03），
S1/S2 按计划"不碰锁、不碰线程"。P0 修复本身是干净的（新锁无反向顺序），但**新增了一条未文档化的锁序
和一个"锁内等 fsync"的取舍**，这两件事必须在 S4 之前写进头文件契约，否则 S4a/S4b 的机械替换很容易
把 `apply_latch_ → latch_`、`快照锁 → latch_` 的既有单向性破坏成死锁。

---

## 7. Q6：是否可进入 S4 RaftCore

### 7.1 进入条件对照

| 条件 | 来源 | 状态 |
|---|---|---|
| S1 完成（单一真相） | doc12 §2 步骤 1 | ✅ 基本完成（§4） |
| S2 完成（骨架+纯函数+接线+单测+`check_layers`） | doc12 §2 步骤 2 | ⚠️ 3/4：纯函数未接线、客户端消息/消费方 include 未迁（`check_layers.sh` 只查 `replicated_wal.h` 依赖，不查消息头，当前通过但不覆盖 R4） |
| S3 完成（13 死字段 + 恒 0 指标 + 锁序/metrics 收尾） | doc12 §2 步骤 3；doc13 R1 | ❌ **未开始**（`tcp_transport.h:407-431` 13 个字段仍在；`snapshot_send_ratio` 仍读死向量，`cpp:1680-1690`） |
| R2（`StepDownLocked`） | doc13 §5.4 | ✅ |
| R3（append+WAL 原子化；Apply 串行 + 快照标号） | doc13 §5.4 | ⚠️ 只完成 R-INV-05 一半（WAL 顺序），Apply/快照标号未做 |
| R4（install 与 AE 串行 + 回调契约） | doc13 §5.4 | ❌ 未做（R-SNAP-01/03/04/07） |
| R5（lease/ReadIndex 校验） | doc13 §5.4 | ❌ 未做（R-INV-14 等） |
| 验证基线（Windows 构建 + Linux ctest + TSan） | doc12 §2.0 | ⚠️ Windows 关键 target 绿；Linux/TSan 未跑；新测试未进 CI |

### 7.2 判定

- **S4a（`RaftCore` 聚合打包，仍由 ReplicaServer 持有）：条件性 GO。**
  它只搬字段/引用别名、不改控制流，与 R3/R4/R5 的算法缺陷正交；技术上在 S3 完成后即可做。
  但必须先满足 §8 的 B1（S3/R1）、B2（S2 接线决策）、B3（验证基线/CI）、B5（P0-2 性能取舍）、B6（锁序/线程契约文档化）、B8（回滚基线）。
- **S4b（所有权转给 RaftNode）：条件性 GO（在 S4a 验收后）。**
  风险点已从"算法"转移到"生命周期/锁所有权"：`RaftCore` 的 `latch_`/`LogStore` 换成 RaftNode 成员，
  `ReplicaServer` 用引用别名过渡；必须先补 R-TH-01/02（线程锁/幂等）与指标对象地址稳定性（doc12 R5），
  否则 4b 会把"隐式契约"变成悬垂指针/UAF。doc12 S4b 说"零 body 改动"在**方法与字段**层面成立，
  但 `RaftNode` 构造签名、`RaftDeps`、`LogStore` 所有权都要改，属于"机械但非零"的改动，验收要按编译驱动全量 target。
- **S5（算法方法迁入 RaftNode）：明确 NO-GO。** 前置 R3/R4/R5 大半未做；把带 P1 缺陷的 Propose/Apply/
  install 路径搬进新类后，缺陷会与新的锁所有权纠缠，定位成本反而更高（doc12 §4 的 R2/R6/R7）。
  尤其是 R-SNAP-01/07（install 回调在 service 锁内重入 `latch_`）和 R-INV-08（无 apply 互斥），
  必须在 S5b 之前修完。

### 7.3 为什么"锁/线程/快照风险仍在"不阻塞 S4a/4b

S4a/4b 是**所有权搬迁**，不是行为修复：只要（1）同一把 mutex 对象、同一临界区结构；（2）`RaftCore`
字段顺序/名字不变；（3）引用别名的生命周期由成员声明顺序保证；（4）编译驱动替换完整——现有 P1 风险
会原样进入 RaftNode，不会因搬家而变坏。**唯一会变坏的是"隐式契约"**（线程 join 顺序、锁序、回调锁级别），
所以 S4 的门槛不是"修完所有 P1"，而是"把 P1 涉及的契约显式化"（B6 + doc13 §4.4 回调契约）。

---

## 8. Q7：阻塞项清单（按进入 S4 的顺序）

> 级别：**P0** = 进 S4 前必须修；**P1** = 进 S4a 前必须修（S4b/S5 前必须修）；**P2** = 进 S5 前必须修；**P3** = 记录。

| ID | 级别 | 阻塞什么 | 证据 | 动作 / 验收 |
|---|---|---|---|---|
| **B1** | P0 | S4a（doc12 顺序 S3 在 S4 前；doc13 R1） | 13 死字段仍在 `tcp_transport.h:407-431`（`snapshot_index_`/`snapshot_bytes_`/`snapshot_chunk_budget_`/`snapshot_stage_*`/`snapshot_take_latch_` 在 cpp 中 0 引用；`snapshot_offset_` 等只被死指标读写）；`raft_snapshot_send_ratio` 恒 0（`cpp:1680-1690`）；`SetMetrics` ABBA（`cpp:1661-1691` + `metrics.cpp:83-84`） | 执行 doc12 §2 步骤 3 + doc13 R-LK-01/02/03：删死字段、`SnapshotService::SendProgress(peer)`、`SetMetrics` 锁外注册、锁层级写进头文件；验收 `metrics_test` + `curl /metrics` 中 ratio 非恒定 + `tcp_transport.h` 字段区缩短 |
| **B2** | P0 | S4/S5（doc12 §4-R4） | 纯函数 0 生产调用方（`RaftNode::` 只出现在 raft_node.cpp/test）；客户端 4 结构体仍在 `tcp_transport.h:51-76`；`in_memory_raft_transport.h:11`、`snapshot_service.cpp:14`、`client_transport.h:7` 仍 include tcp_transport.h | 拍板：①纯函数是否在 S4 前接线（建议接线，但把 clamp 作为独立"行为变化" commit + 记录）；②客户端消息迁 `raft_messages.h`（S5d 硬前置）；③消费方 include 迁移；④把 §5.3 的 clamp 决策写进 doc12/13 |
| **B3** | P0 | S4 的"验证基线"（doc12 §2.0/§5） | 新测试不在 CI：`scripts/linux/ci.sh:30` 的 TARGETS 无 `raft_state_test`/`raft_node_test`/`raft_p0_regression_test`；P0-2 无测试；P0-1 只覆盖 9 条路径中的 Vote 一条（两个用例）；Windows 上 `multi_node_test.cpp:32`、`prevote_test.cpp:38` 整文件 POSIX-only，P0 原始受害场景在本机无法验证 | 补测试并进 CI：T-02（Apply higher term 清票）、AE 回复更高 term、Query(request.term)、`on_higher_term` 落盘失败、T-03（并发 Propose + 重启对账）；CI TARGETS 加 3 个新 target；跑 Linux `ctest` + `build-tsan`（doc12 §2.0 模板） |
| **B4** | P1 | S4b/S5b 的 term 契约 | `on_higher_term` `(void)`（`cpp:1147`，回调类型 `snapshot_service.h:32` 是 void）；`adopt_leader` 失败 `reply.term=0`（`snapshot_service.cpp:242-245`）；§3.5 的 7 条手写降级路径不清 `current_term_committed_`；`StepDownLocked` 无 `term > current` 断言 | 回调改 `bool`；`reply.term` 先赋值；抽 `BecomeFollowerLocked` 统一所有降级（或至少 S4a 机械替换时并入）；加 assert；补 `CurrentTermCommitted()` 的 role 条件（doc13 R-INV-04） |
| **B5** | P1 | S5d（Propose 迁移） | `log_append_latch_` 跨越阻塞 `wal_writer_->Append`（`cpp:2196-2229`；`wal_writer.cpp:63-73` 阻塞等 done）→ Propose 串行、组提交失效；Linux 可量化（fsync 计数/吞吐） | 拍板 A（接受）或 B（WAL 记录加 index，兼容旧格式，doc13 §3.2 方案 B）；若是 A，写进 S4/S5 文档并加"不要为了性能撤锁"的警告；若是 B，列为独立前置任务并带磁盘格式版本号 |
| **B6** | P1 | S4a/S4b（锁/线程所有权） | 新锁序只存在于函数体：`log_append_latch_ → latch_`（`cpp:2197→2199`、`2040→2042`）；`StartRaft/StopRaft` 无锁（`cpp:1770-1783`）；`Start()` 不可重入（`1210-1241`）；`Shutdown` 无 stopping 状态（`1785-1791`）；运行期 setter UAF（`SetStateMachine/SetSnapshotStore/SetTransport` 1484-1494/1733-1739）；`SetMetrics` ABBA（B1） | 把 doc12 §1.6 锁序 + 新增 `log_append_latch_` 规则写进 `tcp_transport.h`/`raft_node.h` 文件头；给 Start/Stop/StartRaft/StopRaft 加 `lifecycle_latch_` + 幂等；`Shutdown` 先置 stopping；setter 冻结或加生命周期断言（注意 `chunked_snapshot_test.cpp:405` 有 Start 后 SetTransport 用法，不能 assert-only）；S4b 一并把线程所有权搬进 RaftNode |
| **B7** | P2（S5b 前必须） | S5b（Apply/install 迁移） | R-SNAP-01：`InstallChunk` 无 `apply_latch_`（`cpp:1534-1536`，`snapshot_service.cpp:236-344`）；`install_base` 无条件回退 commit/applied + 忽略 WAL reset 返回（`cpp:1178-1190`）；R-SNAP-04 先 publish 再 restore（`snapshot_service.cpp:302-323`）；R-SNAP-07 回调持 service 锁重入 `latch_`（`snapshot_service.cpp:258-326`）；R-SNAP-10 / R-INV-08（`snapshot_service.cpp:27-47` + `cpp:1450-1474`）；R-INV-09（self match 用 LastIndex 而非 persisted） | 按 doc13 §5.4 R4/R3 修复；`install_base` 改为 `max()` 且失败回滚；`apply_mutex_` 串行 ApplyCommitted/TakeSnapshot；回调契约写进 `snapshot_service.h`（doc13 §4.4）；补 T-04/T-05/T-06/T-07 |
| **B8** | P1（流程） | 所有后续步骤的可回滚性 | 不是 git 仓库；`artifacts/rollback/` 不存在（doc13 §5.4 R0 未执行）；`tcp_transport.h/.cpp` 被 4 个模块叠加，无 commit 边界 | 在 S4 前执行 doc13 §5.4 的 R0：`git init` + 初始 commit（推荐），或把待改文件拷到 `artifacts/rollback/R0/`；之后每步一个 commit（S4a/S4b 分开），验收时用 `git diff -w` 检查"只有前缀变化" |
| **B9** | P2（范围外红测） | Windows 侧回归门禁可信度 | `chunked_snapshot_test` 4/5 失败（本机实测）；根因复现：`SnapshotStore::SaveFromFile` 用 `fopen("rb")` 打开 state.bin 后调 `file::SyncFile`，Windows 的 `_commit` 对只读句柄返回 `EBADF`（`file_util.cpp:27-33`、`snapshot_store.cpp:329-341`；独立探针输出见附录 C）。Linux 的 `fsync` 对只读 fd 合法，故 CI 不受影响；该缺陷早于本审核基线（`snapshot_store.cpp` 10:50 最后修改），**不是 4 个模块引入** | 单独修：打开 `rb+` 或复用 `ofstream` 的写句柄做 fsync；修后重跑 `chunked_snapshot_test`。在此之前，**Windows 全绿不能作为 S4 验收口径**，需在验收说明里排除该已知红 |
| **B10** | P3（文档） | 评审可追溯性 | ①`raft_node.h:84-86` 注释对偶数 n 的多数派个数公式错误；②doc11 §4.2 仍写"SnapshotService 未抽出"（与现状不符，doc12 §0.1 已指出）；③doc12 步骤 2 的"客户端消息迁移/消费方 include"未标部分完成；④P0-2 的性能取舍与 `log_append_latch_` 锁序没有文档；⑤`ResetElectionDeadline` 的 RNG 流不逐位等价 | 随 B1/B2 一起更新 doc12/doc13 的状态标记；新增 §5.3 clamp 的"行为变化"记录；在 `raft_node.h` 写清"纯函数尚未接线"的 TODO 与 S4 接线前置 |

**非阻塞但应记录（P3，无需在 S4 前处理）**：

1. `MajorityIndex` 注释公式（上文 B10-①）；
2. `StepDownLocked` 在更高 term Apply / 授票路径会重复重置 deadline（§6.2-N4），仅多抽一次随机数；
3. `Query(request.term)` 可被客户端用于触发退位（旧实现本来就会抬 term，行为变化是"更彻底的降级"）；建议在协议文档里写明客户端 term 语义；
4. `SetClusterSize` 不镜像 `SetClusterPorts` 的 lease/deadline 副作用（S4 接线陷阱，§5.5）；
5. `CommitAdvance` 与 doc12 计划名 `ComputeCommitAdvance` 不一致（记录即可）；
6. `RaftNode` 的 `RaftDeps` 当前只有 3 个依赖，S4/S5 需按 doc12 §1.4 扩到 6 个；
7. `test/CMakeLists.txt:5` 的 `GLOB_RECURSE` 使新增测试需要重新 configure（本次已实测）。

---

## 9. 附录

### A. 本次运行的命令

```powershell
# 配置（新增测试文件后必须重新 configure；test/CMakeLists.txt:5 用 GLOB_RECURSE）
cmake -S . -B build

# 构建（Ninja + MinGW g++ 13.2，RelWithDebInfo）
ninja -C build raft_node_test raft_state_test raft_p0_regression_test
ninja -C build election_test prevote_test multi_node_test durability_test symmetric_raft_test
ninja -C build metrics_test auth_test append_batch_test snapshot_test snapshot_state_test `
              compaction_test chunked_snapshot_test partition_test

# 运行
.\build\test\raft_node_test.exe --gtest_brief=1
.\build\test\raft_node_test.exe --gtest_brief=1 --gtest_shuffle --gtest_repeat=3
.\build\test\raft_state_test.exe --gtest_brief=1
.\build\test\raft_p0_regression_test.exe --gtest_brief=1 --gtest_repeat=5
.\build\test\election_test.exe --gtest_brief=1
.\build\test\durability_test.exe --gtest_brief=1
.\build\test\metrics_test.exe --gtest_brief=1
.\build\test\snapshot_state_test.exe --gtest_brief=1
.\build\test\compaction_test.exe --gtest_brief=1
.\build\test\chunked_snapshot_test.exe --gtest_brief=1
# ...（其余 target 同）
```

### B. 审核前后源码哈希（证明未改代码）

审核开始时与结束时 SHA256 一致（10 个文件 = 9 个源码/测试 + `src/replication/CMakeLists.txt`）：

```text
FA87A9A24487E837EECF28C973AD50F3505821DAABB6183976A6CBA0E80A90AC  src/include/replication/raft_node.h
7945C25447001C0BFED01941E0C6C4910243F73078835DDAEC485F7E019F44D6  src/replication/raft_node.cpp
54F61C16AFC447E34EC0C3D89E1E69E94D4212A52E6454D4E0A33CA0048E68F0  src/include/replication/raft_state.h
DC3D2A301641C8B503558DC3BB7982C8B6D74AF92404AAAB622D0DFC4BBC1AB1  src/include/replication/raft_messages.h
A4201FBBFAB38D91F1ACBE5446DE2193623D7A37A6EFD4BDF731420B528692B7  src/include/replication/tcp_transport.h
75A31FF8A200AB444CA4C9CCFD14FF5E3B15F30EE52657A58EB7883BBAFEB216  src/replication/tcp_transport.cpp
CDC1DF4EB726873657D6061C5D2D14953748A89CBE1ECCDB3DF111D57A14441B  test/replica/raft_node_test.cpp
BD3305F702D1CDB4D7DBA3D68D347D8166FED9510907D0EA50A8CC34D6B84A95  test/replica/raft_p0_regression_test.cpp
24FAC2CA53B49D3D8A843AF31EE4C236F4BF9BA7056585C03475FFBE0D81791E  test/replica/raft_state_test.cpp
61D73DA7C7CB4E46AC10404D4B0371A0BE6A39AE85C910C6917B52D54E03A79D  src/replication/CMakeLists.txt
```

> 本次审核只新增本文件（`docs/整合/14_Phase4已完模块审核.md`），并重建了 `build/` 下的构建产物；
> `src/`、`test/`、`tools/` 下没有任何文件被修改。

### C. `chunked_snapshot_test` Windows 红测的根因复现（范围外，供排障）

用独立探针（不修改仓库，仅链接当前 `build/lib/libbustub.a`）复现：

```text
state bytes=34
chunk offset=0  size=16 sent=1 success=1 installed=0 next_offset=16
chunk offset=16 size=16 sent=1 success=1 installed=0 next_offset=32
chunk offset=32 size=2  sent=1 success=0 installed=0 next_offset=34
  server: LogSize=0 InMem=0 LastApplied=0 SnapshotIndex=0 storeLatest=0 walBase=0
--- snap dir entries ---
  .../incoming-3.part (34 bytes)      ← 最后一块已写完
  .../snap-3.tmp/state.bin (34 bytes) ← 拷进临时代目录成功
direct SaveFromFile=0 error=cannot fsync state.bin storeLatest=0
```

单独验证 `_commit` 语义（MinGW）：

```text
rb : r=-1 errno=9 (Bad file descriptor)
rb+: r=0
```

结论：`SnapshotStore::SaveFromFile` 在 `snapshot_store.cpp:329-341` 用 `fopen(state_out,"rb")`
打开只读句柄后 `file::SyncFile`（`file_util.cpp:27-33` 的 `_commit`）在 Windows 上必然失败 →
`SaveFromFile` 返回 false → `InstallChunk` 最后一块失败 → 4 个依赖"完整安装"的用例全红。
Linux 的 `fsync` 对只读 fd 合法，所以 CI（Linux）不暴露。**与 P0/S1/S2 三个模块无关**（该文件
`snapshot_store.cpp` 最后修改 10:50，早于 doc13 基线），但会污染 Windows 回归口径（B9）。

### D. 本次审核未覆盖的内容

1. Linux/WSL `ctest` 全量与 `build-tsan`（本机只有 Windows/MinGW，无 TSan）；
2. ASan/UBSan/Valgrind/覆盖率；
3. `build-tests` 全量编译与 33 个 CI target 的完整执行；
4. 工具/演示程序（`bustub-replica`、`raftctl`、`replicationd`）的实跑；
5. 逐字节 diff（无 git 基线，见 §1.4）；
6. 性能测量（P0-2 的 fsync 串行化只有静态论证，未做吞吐对比）。

---

*本文是审核文档，不是完成度声明。按当前证据：P0-1/P0-2 的**正确性**已达成（有 3 处残留）；
S1 的**单一真相**在 `ReplicaServer` 范围内达成（派生态未收口）；S2 的**纯函数语义**在正常输入下等价
（越界 clamp 是行为变化且未接线）；**Phase 4 的 RaftNode 仍未完成**，S4 只能在 B1–B8 清完后开始。*
