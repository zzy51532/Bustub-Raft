# P1-S5 完成报告 — raft 选举拆分（49b §3.7）

> **结论**：**PASS**。`raft_node.cpp` 中 **10 个成员函数定义**（`ResetElectionDeadlineLocked` /
> `BecomeFollowerLocked` / `StepDownLocked` / `BecomeCandidateLocked` / `Vote` / `StartRaft` /
> `RaftStarted` / `StopRaft` / `RaftLoop` / `StartElection`）已机械搬入 `raft_election.cpp`
> （含 3 段 doc 注释，逐字截取）；`raft_node.cpp` **只删 3 段 470 行、零插入、零改写**
> （1742 → 1272 行）；`raft_node.h` **零 diff**；CMake 加 1 个源；`raft_node_internal.h` 无需改动。
> CheckQuorum 退位随 `RaftLoop`、PreVote 两阶段随 `Vote` / `StartElection` 整体搬迁；
> 纯函数 `ResetElectionDeadline`（`static thread_local mt19937 rng`）按 §3.7 留在 `raft_node.cpp`。
> 等价性 **74/74** 项 PASS（**10/10 函数体逐字节 + 逐 token 相等**、逐函数锁 token 相等、调用点守恒）。
> WSL 构建 3 个 target + 10 个回归测试 target 全绿（**85 用例：84 PASS / 1 SKIP / 0 FAIL**，
> 另 `election_test --gtest_repeat=5 --gtest_shuffle` 20/20 PASS）；Windows `bustub_replication`
> 编译通过（RC=0）；`verify_dir1.sh --static-only` **PASS（6/0，before/after 逐字节相同）**；
> `verify_phase6` / `check_layers` / `lint_docs` / clang-format（本步两文件 clean）全 PASS。
> **未做 S6**（`raft_replication.cpp` / `raft_read.cpp` 等不存在，复制/读/快照定义仍在 `raft_node.cpp`）。

| 项 | 值 |
|---|---|
| 阶段 | P1（49b）**S5：raft 选举拆分** |
| 基线 | `artifacts/rollback/P1_S5_20261202/`（P1-S4 after，3 文件备份，`sha256sum -c` 3/3 OK） |
| before `raft_node.cpp` | 1742 行 / 79329 B / 9995 tokens / sha256 `ebf29ffc…` |
| after `raft_node.cpp` | **1272 行** / 58117 B / 7336 tokens / sha256 `91bae30d…`（−470 行，删除率 27.0%） |
| 新 `raft_election.cpp` | **511 行** / 22788 B / 2718 tokens / sha256 `e28736a0…`（**10 个定义**，被搬 432 行 / 2659 tokens / 19498 B + 脚手架 41 行 / 59 tokens） |
| 被搬函数 | **10 个**（清单与 49b §3.7 / §2.3 一致）；函数体 432 行 / 2659 tokens |
| 等价性 | **74/74 检查 PASS**；10/10 函数体逐字节 + 逐 token；锁 token 全集守恒；调用点守恒 |
| 测试 | 必需 4 target + 追加 6 target：**85 用例（84 PASS / 1 SKIP / 0 FAIL）**；election repeat5 20/20 PASS |
| 门禁 | `verify_dir1.sh --static-only` **PASS**（6/0，before/after 逐字节相同）；phase6/layers/docs/format 绿 |
| 回滚 | 一条命令：`bash artifacts/rollback/P1_S5_20261202/_meta/rollback.sh --yes` |

---

## 1. 依据与边界

- **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.7（S5）](../../../../docs/整合/_drafts/49b_readability_p1.md)：
  新增 `raft_election.cpp`：`ResetElectionDeadlineLocked`、`BecomeFollowerLocked`、`StepDownLocked`、
  `BecomeCandidateLocked`、`Vote`、`StartRaft`/`RaftStarted`/`StopRaft`/`RaftLoop`、`StartElection`。
  `CheckQuorum` 退位在 `RaftLoop` 内、PreVote 两阶段在 `Vote` / `StartElection` 内，**不是独立函数**，
  随宿主函数整体搬迁（本报告 §2.2 逐函数标注）。
- **§3.7 显式约束**：纯函数 `ResetElectionDeadline`（`static thread_local std::mt19937 rng`）留在
  `raft_node.cpp`，**只搬调用方** `ResetElectionDeadlineLocked`（已在 E6 校验）。
- **纯移动原则（§3.0 / §4.8 白名单）**：只搬定义、不改 token、不改调用点、不改锁序；
  函数体逐字节截取（`apply_s5_split.py` 按行号切块，不经过手工编辑）；新文件只含
  namespace 开闭 + include + 文件头注释 + 从原文件逐字截取的文本。
- **允许的预期差异**：D1 include 块（新文件自带）、D6 跨文件定义顺序不比较；
  `raft_node.cpp` 侧**只删除、不插入任何行**（比 S4 更纯：S4 还需插入内部头 include/using，S5 不需要）。
- **本次范围**：S5 一步。**未做 S6–S9**（replication/read/snapshot 拆分、CMake 分组重排、文档/脚本锚点更新）；
  `raft_node.cpp` 段注释原样保留（纯移动纪律，统一清理留给 S8/S9）。
- **平台**：WSL Ubuntu 26.04（g++ 15.2.0 / cmake 4.2.3 / Ninja；构建 + 测试 + 静态门禁）、
  Windows MinGW 13.2.0（`bustub_replication` OBJECT 编译）。

---

## 2. 改动面

| 文件 | before | after | 变化 |
|---|---|---|---|
| `src/replication/raft_node.cpp` | 1742 行 / 79329 B / 9995 tokens / `ebf29ffc…` | **1272 行** / 58117 B / 7336 tokens / `91bae30d…` | **−470 行 / ±0 行**（纯删除 3 段；无 include/using 变更） |
| `src/replication/raft_election.cpp` | — | 511 行 / 22788 B / 2718 tokens / `e28736a0…` | **新增**：脚手架 41 行 + 被搬原文 470 行（10 个定义含 doc 注释） |
| `src/replication/CMakeLists.txt` | 113 行 / 5288 B / `eed35c5b…` | 116 行 / 5524 B / `49d1e538…` | **+3 行**（2 注释 + `raft_election.cpp`） |
| `src/include/replication/raft_node.h` | 889 行 / 50003 B / `5a0309f1…` | 889 行 / 50003 B / `5a0309f1…` | **零 diff**（61 条兼容 API 门禁自动过） |
| `scripts/linux/verify_dir1.sh` | `2ffd42bc…` | `2ffd42bc…` | **未改** |
| `src/replication/raft_node_internal.h` | `44d21521…` | `44d21521…` | **未改**（S5 无新增跨 TU 共享声明，`InvokeTestHook` 调用点均不在本步搬迁函数内） |

### 2.1 `raft_node.cpp` 的改动是"只删 3 段"（`_meta/raft_node.diff`，490 行 unified diff）

- `apply_s5_split.py` 自检 + `s5_equiv.py` E2 双重证明：**after == before − 3 段**（在原 3 处插回被删段后
  逐字节还原）；`difflib` 显示 **只有 3 处 `delete`，0 处 `replace`/`insert`**；删除行合计 **470**。
- 删除段（before 行号，1-based 含端点；末尾空行一并删除以保持空行结构）：
  - `387-392`：`ResetElectionDeadlineLocked`（5 行定义 + 1 空行）；
  - `418-584`：`BecomeFollowerLocked` … `Vote`（doc 注释 + 4 个定义，166 行 + 1 空行）；
  - `793-1089`：`StartRaft` … `StartElection`（5 个定义，296 行 + 1 空行）。
- 470 = 函数定义 432 行 + doc 注释 28 行 + 段内/末尾空行 10 行。
- 保留段全部未变：其余 76 个 `RaftNode` 定义（含 `AppendEntries`/`ReplicateOnce`/`Propose`/`Query`/
  `InstallSnapshot`）、其余 include、全部段注释（含 "leader 循环与客户端路径" / "follower 入站" 横幅）
  与纯函数 `ResetElectionDeadline` 一字未动。

### 2.2 逐函数映射（before 行号 = P1-S4 after 工作区）

| # | before `raft_node.cpp` | 内容 | after 去向 |
|---:|---|---|---|
| 1 | 387-391（5 行） | `ResetElectionDeadlineLocked`（只负责 latch_ 内写回 deadline） | `raft_election.cpp:41-45` |
| 2 | 418-438（21 行） | `BecomeFollowerLocked` + doc 注释（R-INV-04 降级收口） | `raft_election.cpp:61-67`（doc 47-60） |
| 3 | 440-469（30 行） | `StepDownLocked` + doc 注释（I4 先落盘再改内存） | `raft_election.cpp:73-98`（doc 69-72） |
| 4 | 471-503（33 行） | `BecomeCandidateLocked` + doc 注释（C5 抬 term + 自投票） | `raft_election.cpp:110-132`（doc 100-109） |
| 5 | 505-583（79 行） | `Vote`（**PreVote 分支** + 正式投票落盘） | `raft_election.cpp:134-212` |
| 6 | 793-817（25 行） | `StartRaft`（lifecycle_latch_ 串行化 + 线程创建） | `raft_election.cpp:214-238` |
| 7 | 819（1 行） | `RaftStarted`（原子读） | `raft_election.cpp:240` |
| 8 | 821-839（19 行） | `StopRaft`（幂等 join / 自线程停机） | `raft_election.cpp:242-260` |
| 9 | 841-890（50 行） | `RaftLoop`（**CheckQuorum 退位** + 选举/心跳触发） | `raft_election.cpp:262-311` |
| 10 | 892-1088（197 行） | `StartElection`（**PreVote 阶段 1** + 正式选举阶段 2 + no-op 提交） | `raft_election.cpp:313-509` |

> 纯函数 `ResetElectionDeadline`（before 1727-1741，含 `static thread_local std::mt19937 rng`）
> **留在 `raft_node.cpp` 末尾**，与 §3.7 一致；本步不搬、不改。

---

## 3. 等价性证明（`_meta/s5_equiv.py`，**74/74 PASS**）

| 组 | 检查内容 | 结果 |
|---|---|---|
| E1 | before 副本 sha256 = 登记基线；`raft_node.h` 零 diff；CMake before 基线；12 个冻结文件 sha256 不变；S6/S7 新文件不存在 | PASS（17 项） |
| E2 | `raft_node.cpp` after == before − 3 段（插回逐字节还原）；行数账 1742−470=1272；diff 只有 3 处 delete（0 replace/insert）；删除行合计 470 | PASS（5 项） |
| E3 | **10/10 定义**「签名→右花括号」**逐字节 + 逐 token + 逐函数锁 token 相等**；每个定义恰好 1 处且只在 election | PASS（21 项） |
| E4 | **调用点守恒**：10 个选举函数 + 纯函数 `ResetElectionDeadline` 的全仓 token 出现次数 before == after；锁 token 全集守恒（`scoped_lock=75, unique_lock=4, latch_=72, apply_latch_=3, log_append_latch_=2, apply_mutex_=1, lifecycle_latch=4`）；`raft_node.cpp` 锁 token 减少量 == 被删段锁 token 量 | PASS（13 项） |
| E5 | CMake 恰 +3 行（2 注释 + 1 源）；删新增 3 行后逐字节还原 | PASS（4 项） |
| E6 | 纯函数 `ResetElectionDeadline` 定义留在 `raft_node.cpp`；`static thread_local std::mt19937 rng` 未被搬走；`"check_quorum"` 随 `RaftLoop`、`request.pre_vote` 随 `Vote`/`StartElection` 搬入 election | PASS（4 项） |
| E7 | token 账：before 9995 == after 7336 + 被删段 2659；election 2718 = 被搬 2659 + 脚手架 59；行数账 511 = 470 + 41 | PASS（4 项） |
| E8 | 未做 S6：`AppendEntries`/`ReplicateOnce`/`Propose`/`Query`/`InstallSnapshot` 定义仍在 `raft_node.cpp` | PASS（5 项） |

逐函数明细见 `_meta/evidence/function_equivalence.tsv`，全部 10 行 `bytes_equal=True / tokens_equal=True /
lock_tokens_equal=True`；锁 token 逐函数示例：`Vote`（scoped_lock=1, latch_=1）、`RaftLoop`（scoped_lock=1, latch_=1）、
`StartRaft`（unique_lock=2, lifecycle_latch=2）、`StartElection`（scoped_lock=10, latch_=9, log_append_latch_=1）等。

**"纯移动"的最强证据**：`raft_node.cpp` 没有任何插入行，`election` 文件的被搬文本逐字节来自 before 文件，
且 10 个定义在 before/after 两侧的 token 序列完全相等（注释与空白不影响 token 校验）。

---

## 4. Linux 构建（WSL，`build-linux`）

| 命令 | 结果 | 日志 |
|---|---|---|
| `cmake --build build-linux -j16 --target replicationd raftctl bustub-replica` | **RC=0**；`raft_election.cpp.o` / `raft_node.cpp.o` 编译、`libbustub.a`、3 个可执行文件链接成功；real 94.86 s（含 CMake 重配置 22 s） | `_meta/evidence/build_linux.log` |
| `cmake --build build-linux -j16 --target term_vote_lease_safety_test replication_protocol_test crash_points_test multi_node_test cluster_faults_test election_test prevote_test partition_test symmetric_raft_test` | **RC=0**；15 个编译/链接动作全部成功；real 37.59 s | `_meta/evidence/build_linux_tests.log` |

## 5. 测试（WSL，直接跑 `build-linux/test/<target>`）

| target | 用例 | 结果 | 日志 |
|---|---:|---|---|
| `term_vote_lease_safety_test`（必需） | 14 | **PASS 14** | `run_term_vote_lease_safety_test_linux.log` |
| `replication_protocol_test`（必需） | 10 | **PASS 10** | `run_replication_protocol_test_linux.log` |
| `crash_points_test`（必需；**全量 28 崩溃点**） | 1 harness + 34 | **PASS 34 / SKIP 1**（harness 父用例 + 33 子用例通过；唯一 skip 是"child-only"守护用例） | `run_crash_points_test_linux.log` |
| `multi_node_test`（任务要求 multi_node_cluster_test，仓库无此名 → 用 multi_node_test） | 8 | **PASS 8** | `run_multi_node_test_linux.log` |
| `cluster_faults_test`（必需，若可用 → 可用） | 1 | **PASS 1** | `run_cluster_faults_test_linux.log` |
| `election_test`（§3.7 追加） | 4 | **PASS 4** | `run_election_test_linux.log` |
| `prevote_test`（§3.7 追加） | 2 | **PASS 2** | `run_prevote_test_linux.log` |
| `partition_test`（§3.7 追加） | 3 | **PASS 3** | `run_partition_test_linux.log` |
| `symmetric_raft_test`（§3.7 追加） | 1 | **PASS 1** | `run_symmetric_raft_test_linux.log` |
| `s4_lifecycle_regression_test`（§3.7 追加；生命周期/线程归属） | 7 | **PASS 7** | `run_s4_lifecycle_regression_test_linux.log` |
| **合计** | **85** | **84 PASS / 1 SKIP / 0 FAIL** | `run_tests_summary.txt` |
| `election_test --gtest_repeat=5 --gtest_shuffle`（时序回归） | 5×4 | **20/20 PASS** | `run_election_test_repeat5_shuffle.log` |

> 注：任务写的是 `multi_node_cluster_test`，仓库实际 target 为 `multi_node_test`（test/recovery/multi_node_test.cpp），
> 另 `cluster_faults_test` 存在且已跑；两者均全绿。`crash_points_test` 选择**全量**而非选举 filter
> （该 target 的 28 个崩溃点覆盖 WAL/AE/apply/snapshot/propose；选举无专属崩溃点）。

## 6. 静态门禁

| 门禁 | 结果 | 说明 |
|---|---|---|
| `bash scripts/linux/verify_dir1.sh --static-only` | **PASS（6 PASS / 0 FAIL）** | before/after 日志**逐字节相同**（`cmp` 验证）；61 API 读 `raft_node.h` 零 diff 自动过 |
| `bash scripts/linux/verify_phase6.sh --static-only` | **PASS（4 checks）** | 未受影响 |
| `bash scripts/linux/check_layers.sh` | **PASS** | `[layers] ok：core 不依赖 test harness；下层不依赖 bustub_replica/*` |
| `python3 scripts/lint_docs.py` | **PASS** | 92 个文件，链接/围栏/符号引用通过 |
| `format_check.sh --files raft_election.cpp raft_node.cpp` | **PASS** | 2 个文件符合 `.clang-format`（clang-format 19.1.5） |
| `format_check.sh`（ratchet 全量） | **RC=1（与 P1-S4 完全相同的 14 个既有 debt）** | 债务清单与 P1-S4 **逐项相同**（`format_ratchet_compare.txt`）；`raft_election.cpp` 不在名单（新文件 clean）；无新增 debt |

## 7. Windows 编译（MinGW，`build`）

- `cmake --build build -j8 --target bustub_replication`（先删 4 个受影响 `.obj` 强制重编）→ **RC=0**
- 日志确认实际编译：`raft_election.cpp.obj`、`raft_node.cpp.obj`、`raft_apply.cpp.obj`、`raft_recovery.cpp.obj`
  （`_meta/evidence/build_windows_bustub_replication.log`）。

## 8. 风险与回滚

| 风险 | 评估 | 处理 |
|---|---|---|
| 锁序 / 临界区变化 | **零风险**：函数体逐字节未改（10/10 逐 token 等价），无锁语句增删（锁 token 全集守恒） | E3/E4 证据 |
| timer / 时序常量变化 | **零风险**：`heartbeat_ms_` / `election_timeout_ms_` / sleep(10ms) / grace×3 等文本未动 | 逐字节等价 |
| 调用点变化 | **零风险**：全仓 token 调用次数 before == after（E4） | E4 |
| 链接 / ODR | 同一 `RaftNode` 类定义分散在两个 TU，成员函数声明仍在唯一的 `raft_node.h`；无内联/静态函数外泄 | WSL + Windows 双平台链接/编译通过 |
| 行为回归 | 10 个回归 target 85 用例全绿 + 选举时序压测 20/20 | §5 |
| 回滚 | 一条命令（`rollback.sh --yes`）：还原 3 文件 + 删 `raft_election.cpp` | `MANIFEST.md` §3 |

## 9. 未做 S6（显式边界）

- 不存在 `src/replication/raft_replication.cpp` / `raft_read.cpp` / `raft_snapshot.cpp`；
- `AppendEntries` / `ReplicateOnce` / `Propose` / `Query` / `InstallSnapshot` 定义**仍在** `raft_node.cpp`
  （E8 校验），`raft_replication.cpp` 等 S6 改动留待下一步；
- 未改 `scripts/linux/verify_dir1.sh`、未改测试、未做 S8/S9（CMake 分组整理 / 文档锚点更新）。
