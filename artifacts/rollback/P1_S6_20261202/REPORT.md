# P1-S6 完成报告 — raft 复制 / 写路径 + 读路径拆分（49b §3.8）

> **结论**：**PASS**。`raft_node.cpp` 中 **6 个成员函数定义**（`MajorityIndexLocked` /
> `AdvanceCommitLocked` / `AppendEntries` / `ReplicateOnce` / `Propose` → `raft_replication.cpp`；
> `Query` → `raft_read.cpp`）已机械搬移，**函数体逐字节 + 逐 token 相等**；`raft_node.cpp`
> **只删 1 段 662 行、零插入、零改写**（1272 → 610 行）；`raft_node.h` **零 diff**；
> CMake +4 行（2 注释 + 2 源）。**等价性 110/110 项 PASS**；Linux 构建 `replicationd / raftctl /
> bustub-replica` 与 14 个回归 target 全绿（**125 PASS / 2 SKIP / 0 FAIL**，含 `crash_points_test`
> 全量 28 点）；TSan 3 并发 target ×5 全绿（0 `WARNING: ThreadSanitizer`）；`verify_dir1.sh
> --static-only` **PASS（6/0，与 S5 after 逐字节相同）**；`verify_phase6 / check_layers /
> lint_docs / clang-format` 全 PASS；Windows MinGW `bustub_replication` 编译 RC=0。
> **未做 S7**（`raft_snapshot.cpp` 不存在，快照 11 个定义仍在 `raft_node.cpp`）。

| 项 | 值 |
|---|---|
| 阶段 | P1（49b）**S6：raft 复制 + 读路径** |
| 基线 | `artifacts/rollback/P1_S6_20261202/`（P1-S5 after，3 文件备份，`sha256sum -c` 3/3 OK） |
| before `raft_node.cpp` | 1272 行 / 58117 B / 7336 tokens / sha256 `91bae30d…` |
| after `raft_node.cpp` | **610 行** / 25589 B / 3496 tokens / sha256 `350ba246…`（−662 行，删除率 52.0%） |
| 新 `raft_replication.cpp` | **550 行** / 26573 B / 3091 tokens / sha256 `5a5a8aca…`（5 个定义） |
| 新 `raft_read.cpp` | **190 行** / 8723 B / 868 tokens / sha256 `5c853143…`（Query 1 个定义） |
| 被搬函数体 | **6 个 / 644 行 / 3840 tokens / 31559 B**（清单 = 49b §2.3/§3.8 第 5 行 + 读路径） |
| 等价性 | **110/110 检查 PASS**；6/6 函数体逐字节 + 逐 token + 锁 token 相等；调用点 / 锁 token 全集守恒 |
| 构建 | WSL `replicationd raftctl bustub-replica` RC=0（100.55 s，含重配置）；14 测试 target RC=0（45.89 s） |
| 测试 | **14 target / 125 PASS / 2 SKIP / 0 FAIL**；TSan 3 target ×5 = 15 轮 PASS、0 告警 |
| 门禁 | `verify_dir1.sh --static-only` **PASS 6/0**（before/after 日志逐字节相同）；phase6/layers/docs/format 绿 |
| Windows | MinGW 13.2.0 `bustub_replication` RC=0（`raft_read.cpp.obj` / `raft_replication.cpp.obj` / `raft_node.cpp.obj` 均实际重编） |
| 回滚 | 一条命令：`bash artifacts/rollback/P1_S6_20261202/_meta/rollback.sh --yes` |

---

## 1. 依据与边界

- **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.8（S6）](../../../../docs/整合/_drafts/49b_readability_p1.md)
  与 §2.3 迁移映射表：
  - `raft_replication.cpp`（新）：`MajorityIndexLocked`、`AdvanceCommitLocked`、`AppendEntries`、
    `ReplicateOnce`、`Propose`（5 个）；
  - `raft_read.cpp`（新）：`Query`（1 个；ReadIndex 心跳 + lease 快路径 + `last_applied` 等待 +
    `read_index` 回填）。
- **"以清单为准"**：49b 清单内的 lease **配置/校验方法**（`LeaseValid*` / `SetLease*` /
  `LeaseReads` / `LeaseFallbacks` / `LeaseConfigSafeLocked` / `RevalidateLeaseLocked` /
  `InvalidateLeaseLocked`）与纯函数 `MajorityIndex` / `AdvanceCommitIndex` **按 §2.3 留在
  `raft_node.cpp`**，本步只搬 ReadIndex/lease **读路径实现**（`Query`）。E6c 逐项校验。
- **纯移动原则（§3.0 / §4.8）**：函数体逐字节截取（`apply_s6_split.py` 按行号切块并自检 34 项，
  不经过手工编辑）；新文件只含 banner/文件头注释/include/namespace/`using` + 从原文件逐字截取的文本；
  `raft_node.cpp` 侧**单段连续删除、零插入**。
- **两处注释随行（非代码）**：`follower 入站`（before 407-410）与 `leader 循环与客户端路径`
  （before 614-618）两段 `//===` 段横幅属于被搬空的职责段，随各自首个函数一起搬入
  `raft_replication.cpp`——**纯注释、无 token**，避免 `raft_node.cpp` 留下两个无代码的空段标题。
  逐函数等价、token 账、锁 token 账均按"函数体（签名→右花括号）"比较，不受注释搬迁影响。
- **本次范围**：S6 一步。**未做 S7–S9**：`raft_snapshot.cpp` 不存在；`InstallSnapshot` 等 11 个
  快照定义仍在 `raft_node.cpp`（E8 校验）；未改 `scripts/` / 测试 / `ci.sh` / 其余 12 个冻结文件。
- **平台**：WSL Ubuntu（g++ 15.2.0 / cmake 4.2.3 / Ninja 1.13.2；构建 + 14 target + TSan + 静态门禁）、
  Windows MinGW 13.2.0（`bustub_replication` OBJECT 编译，cmake 3.31.6-msvc6）。

---

## 2. 改动面

| 文件 | before | after | 变化 |
|---|---|---|---|
| `src/replication/raft_node.cpp` | 1272 行 / 58117 B / 7336 tokens / `91bae30d…` | **610 行** / 25589 B / 3496 tokens / `350ba246…` | **−662 行 / +0 行**（单段 387-1048 纯删除） |
| `src/replication/raft_replication.cpp` | — | 550 行 / 26573 B / 3091 tokens / `5a5a8aca…` | **新增**：被搬 505 行函数体 + 脚手架 45 行 |
| `src/replication/raft_read.cpp` | — | 190 行 / 8723 B / 868 tokens / `5c853143…` | **新增**：被搬 153 行 + 脚手架 37 行 |
| `src/replication/CMakeLists.txt` | 116 行 / 5524 B / `49d1e538…` | 120 行 / 5771 B / `ebc67e51…` | **+4 行**（2 注释 + `raft_replication.cpp` + `raft_read.cpp`） |
| `src/include/replication/raft_node.h` | 889 行 / 50003 B / `5a0309f1…` | 889 行 / 50003 B / `5a0309f1…` | **零 diff**（61 条兼容 API 门禁自动过） |
| `src/replication/raft_node_internal.h` | `44d21521…` | `44d21521…` | 未改（`InvokeTestHook` 模板 S4 已在此） |
| `scripts/linux/verify_dir1.sh` | `2ffd42bc…` | `2ffd42bc…` | 未改（本步无需重指） |
| 其余 11 个 S1–S5 冻结文件 | — | — | 未改（E1e 逐项 sha256 校验） |

### 2.1 `raft_node.cpp` 的改动是"单段纯删除"

- `apply_s6_split.py` 自检 + `s6_equiv.py` E2 双重证明：**after == before − 1 段（387-1048，662 行）**
  （在该处插回被删段后逐字节还原）；`difflib` 显示**只有 1 处 `delete`，0 处 `replace`/`insert`**。
- 662 行 = 6 个函数体 644 行 + 段横幅/doc 注释 10 行 + 段内空行 8 行。
- 保留段全部未变：其余 70 个 `RaftNode` 定义（含 `InstallSnapshot` 与全部快照回调）、include、
  lease/观测/纯函数段逐字未动。

### 2.2 逐函数映射（before 行号 = P1-S5 after 工作区，1-based 含端点）

| # | 函数 | before 行 | 行数 | tokens | after 去向 |
|---:|---|---:|---:|---:|---|
| 1 | `MajorityIndexLocked` | 387-394 | 8 | 39 | `raft_replication.cpp:42-49` |
| 2 | `AdvanceCommitLocked` | 396-405 | 10 | 54 | `raft_replication.cpp:51-60` |
| 3 | `AppendEntries` | 413-612 | 200 | 1116 | `raft_replication.cpp:68-267`（含 407-410 横幅 + 412 doc） |
| 4 | `ReplicateOnce` | 620-737 | 118 | 761 | `raft_replication.cpp:275-392`（含 614-618 横幅） |
| 5 | `Propose` | 739-893 | 155 | 1048 | `raft_replication.cpp:394-548` |
| 6 | `Query` | 895-1047 | 153 | 822 | `raft_read.cpp:36-188` |
| — | **合计** | — | **644** | **3840** | — |

> 逐函数明细见 [`_meta/moved_functions.tsv`](_meta/moved_functions.tsv)；逐函数等价见
> [`_meta/evidence/function_equivalence.tsv`](_meta/evidence/function_equivalence.tsv)。

### 2.3 单 TU include 集（编译驱动，删到"再删就编译失败"）

- `raft_replication.cpp`：`raft_node.h`、`<algorithm> <cstddef> <mutex> <string> <thread> <utility>
  <vector>`、`raft_node_internal.h`、`client_messages.h`、`log.h`（`Logger::Event` 持久化告警）、
  `raft_messages.h`、`raft_transport.h`、`snapshot_service.h`、`wal_entry.h`、`wal_writer.h`。
  **不需要** `snapshot_store.h` / `state_machine_host.h` / `wal_log.h`（只做指针比较或未用到）。
- `raft_read.cpp`：`raft_node.h`、`<atomic> <chrono> <mutex> <thread> <vector>`、
  `client_messages.h`、`raft_messages.h`、`raft_transport.h`、`state_machine_host.h`。
  `Query` 不含 `InvokeTestHook` 调用点，故**不引入** `raft_node_internal.h`（E6 校验）。
- 两个新文件均通过 `clang-format 19.1.5 --dry-run --Werror`（`format_check.sh --files` PASS）。

---

## 3. 等价性证明（`_meta/s6_equiv.py`，**110/110 PASS**）

| 组 | 检查内容 | 结果 |
|---|---|---|
| E1 | before 副本 sha256 = 登记基线；`raft_node.h` 零 diff；CMake before 基线；13 个 S1–S5 冻结文件 sha256 不变；2 个新文件存在、`raft_snapshot.cpp` 不存在 | PASS（18 项） |
| E2 | `raft_node.cpp` after == before − 1 段（插回逐字节还原）；行数账 1272−662=610；diff 只有 1 处 delete（0 replace/insert）；删除行合计 662 | PASS（5 项） |
| E3 | **6/6 定义**「签名→右花括号」**逐字节 + 逐 token + 逐函数锁 token 相等**；每个定义恰好 1 处且只在目标文件 | PASS（13 项） |
| E4 | **调用点守恒**：6 个函数名 + `ApplyCommitted`(3) / `StepDownLocked`(6) / `install_fenced_`(6) 的 token 出现次数 before == after；锁 token 全集守恒（`scoped_lock=63, latch_=61, apply_latch_=3, log_append_latch_=1, apply_mutex_=1`）；`raft_node.cpp` 锁 token 减少量 == 被删段锁 token 量 | PASS（11 项） |
| E5 | CMake 恰 +4 行（2 注释 + 2 源）；删新增 4 行后逐字节还原；源列表含两文件 | PASS（4 项） |
| E6 | §3.8 内容边界：5 个复制/写路径定义在 replication、`Query` 在 read；lease/观测/纯函数 12 个仍留 `raft_node.cpp`；读路径标记（`readindex_fallbacks_total_` / `lease_reads_total_`）守恒；**8 类崩溃点钩子**调用点守恒；`InvokeTestHook` 12 = node 3（InstallSnapshot）+ replication 9（AE 5 + Propose 4） | PASS（24 项） |
| E7 | token 账：before 7336 == after node 3496 + 被删段 3840；replication 3091 = 被搬 3018 + 脚手架 73；read 868 = 被搬 822 + 脚手架 46；**新文件 550/190 行均 ≤550 目标** | PASS（7 项） |
| E8 | 未做 S7：`InstallSnapshot` / `SnapshotTermAt` / `SnapshotBaseIndex` / `CompactRaftLog` / `OnHigherTerm` / `OnSnapshotSent` / `AdoptLeader` / `InstallBase` / `FenceInstall` / `InstallFenced` / `InstallFenceReason` 定义仍在 `raft_node.cpp` | PASS（11 项） |
| E9 | S5 不回退：`raft_election.cpp` 冻结哈希不变；10 个选举定义仍在 election 文件 | PASS（10 项） |

**"纯移动"的最强证据**：`raft_node.cpp` 没有任何插入行；新文件被搬文本逐字节来自 before 文件；
6 个定义在 before/after 两侧 token 序列完全相等；全文件锁 token 计数在拆分前后完全相等
（`scoped_lock 63 / latch_ 61 / apply_latch_ 3 / log_append_latch_ 1 / apply_mutex_ 1`）。

---

## 4. Linux 构建（WSL，`build-linux`）

| 命令 | 结果 | 日志 |
|---|---|---|
| `cmake --build build-linux -j16 --target replicationd raftctl bustub-replica` | **RC=0**；`raft_read.cpp.o` / `raft_replication.cpp.o` / `raft_node.cpp.o` 编译，`libbustub.a` 与 3 个可执行文件链接；real 100.55 s（含 CMake 重配置） | [`evidence/build_linux.log`](_meta/evidence/build_linux.log) |
| `cmake --build build-linux -j16 --target <14 个测试>` | **RC=0**；14 个 target 链接成功；real 45.89 s | [`evidence/build_linux_tests.log`](_meta/evidence/build_linux_tests.log) |
| `cmake --build build-tsan -j16 --target replication_concurrency_test partition_test cluster_faults_test` | **RC=0**；libbustub + 3 target 链接成功 | [`evidence/build_tsan.log`](_meta/evidence/build_tsan.log) |

产物：`build-linux/bin/replicationd`（108.5 MB）、`raftctl`（1.8 MB）、`bustub-replica`（108.0 MB），
时间戳 03:00（晚于最终源码 02:57:46，见 [`evidence/build_linux_binaries.txt`](_meta/evidence/build_linux_binaries.txt)）。

## 5. 测试（WSL，直接跑 `build-linux/test/<target>`）

| target | 用例 | 结果 | 日志 |
|---|---:|---|---|
| `wal_ack_durability_test`（任务必需） | 11 + 1 skip | **PASS 11 / SKIP 1** | [`run_wal_ack_durability_test_linux.log`](_meta/evidence/run_wal_ack_durability_test_linux.log) |
| `multi_node_test`（任务必需；任务写 multi_node_cluster_test，仓库无此名） | 8 | **PASS 8** | [`run_multi_node_test_linux.log`](_meta/evidence/run_multi_node_test_linux.log) |
| `term_vote_lease_safety_test`（任务必需） | 14 | **PASS 14** | [`run_term_vote_lease_safety_test_linux.log`](_meta/evidence/run_term_vote_lease_safety_test_linux.log) |
| `replication_protocol_test`（任务必需） | 10 | **PASS 10** | [`run_replication_protocol_test_linux.log`](_meta/evidence/run_replication_protocol_test_linux.log) |
| `crash_points_test`（任务必需；**全量 28 崩溃点**） | 1 harness + 33 + 1 skip | **PASS 34 / SKIP 1** | [`run_crash_points_test_linux.log`](_meta/evidence/run_crash_points_test_linux.log) |
| `query_read_index_test`（任务写 read_index_test，仓库无此名 → 用此 target） | 4 | **PASS 4** | [`run_query_read_index_test_linux.log`](_meta/evidence/run_query_read_index_test_linux.log) |
| `log_replication_test`（§3.8 追加） | 9 | **PASS 9** | [`run_log_replication_test_linux.log`](_meta/evidence/run_log_replication_test_linux.log) |
| `replication_concurrency_test`（§3.8 追加） | 1 | **PASS 1** | [`run_replication_concurrency_test_linux.log`](_meta/evidence/run_replication_concurrency_test_linux.log) |
| `append_batch_test`（§3.8 追加） | 2 | **PASS 2** | [`run_append_batch_test_linux.log`](_meta/evidence/run_append_batch_test_linux.log) |
| `linearizability_test`（§3.8 追加） | 7 | **PASS 7** | [`run_linearizability_test_linux.log`](_meta/evidence/run_linearizability_test_linux.log) |
| `raft_p0_regression_test`（§3.8 追加） | 10 | **PASS 10** | [`run_raft_p0_regression_test_linux.log`](_meta/evidence/run_raft_p0_regression_test_linux.log) |
| `tcp_robustness_test`（§3.8 追加） | 3 | **PASS 3** | [`run_tcp_robustness_test_linux.log`](_meta/evidence/run_tcp_robustness_test_linux.log) |
| `crash_matrix_test`（§3.8 追加） | 4 | **PASS 4** | [`run_crash_matrix_test_linux.log`](_meta/evidence/run_crash_matrix_test_linux.log) |
| `dst_test`（§3.8 追加） | 8 | **PASS 8** | [`run_dst_test_linux.log`](_meta/evidence/run_dst_test_linux.log) |
| **合计** | **125 + 2 skip** | **PASS 125 / SKIP 2 / FAIL 0** | [`run_tests_summary.txt`](_meta/evidence/run_tests_summary.txt) / [`test_totals.txt`](_meta/evidence/test_totals.txt) |

- **28 崩溃点覆盖**：`crash_points_test --gtest_list_tests` 中 28 个点名（P1-P6 / F1-F6 / S1-S5 /
  I1-I7 / A1-A4 各 1）全部在列并全量执行（[`crash_points_28_names.txt`](_meta/evidence/crash_points_28_names.txt)）；
  唯一 skip 是 child-only 守护用例 + wal_ack 的 1 个同类守护用例（与 S5 口径一致）。
- **TSan（49b §3.8 子集）**：`replication_concurrency_test` / `partition_test` / `cluster_faults_test`
  各 `--gtest_repeat=5 --gtest_shuffle` → **3 target × 5 轮全 PASS（25 个用例执行）、0 个
  `WARNING: ThreadSanitizer`**（[`run_tsan_summary.txt`](_meta/evidence/run_tsan_summary.txt)）。

## 6. 静态门禁

| 门禁 | 结果 | 说明 |
|---|---|---|
| `bash scripts/linux/verify_dir1.sh --static-only` | **PASS（6 PASS / 0 FAIL）** | before（S5 after）/ after 日志**逐字节相同**（0 字节 diff，[`verify_dir1_before_after_compare.txt`](_meta/evidence/verify_dir1_before_after_compare.txt)）；61 API 读 `raft_node.h` 零 diff 自动过 |
| `bash scripts/linux/verify_phase6.sh --static-only` | **PASS（4 checks）** | 未受影响 |
| `bash scripts/linux/check_layers.sh` | **PASS** | `[layers] ok：core 不依赖 test harness；下层不依赖 bustub_replica/*` |
| `python3 scripts/lint_docs.py` | **PASS** | 92 个文件，链接/围栏/符号引用通过 |
| `format_check.sh --files raft_replication.cpp raft_read.cpp raft_node.cpp` | **PASS** | 3 个文件符合 `.clang-format`（19.1.5） |
| `format_check.sh`（ratchet 全量） | **RC=1（既有 debt，非本步新增）** | 失败清单与 P1-S5 **逐项相同**（14 个既有 debt 文件，含未改的 `raft_node.h`/`tcp_transport.h` 等）；`new` 计数 8 → 10 只是因为新增的 2 个文件**已 clean**；本步 3 文件均不在失败清单 |

## 7. Windows 编译（MinGW，`build`）

- `cmake --build build -j8 --target bustub_replication`（先删 6 个受影响 `.obj` 强制重编）→ **RC=0**
- 日志确认实际编译：`raft_read.cpp.obj`、`raft_replication.cpp.obj`、`raft_node.cpp.obj`、`raft_apply.cpp.obj`、
  `raft_election.cpp.obj`、`raft_recovery.cpp.obj`（[`evidence/build_windows_bustub_replication.log`](_meta/evidence/build_windows_bustub_replication.log)）。

## 8. 风险与回滚

| 风险 | 评估 | 处理 |
|---|---|---|
| 锁序 / 临界区变化 | **零代码变化**：6/6 函数体逐字节未改，锁 token 全集守恒（63/61/3/1/1） | E3/E4 |
| ACK / commit / apply 调用点变化 | **零变化**：`ApplyCommitted`(3)、`AdvanceCommitLocked`、`StepDownLocked`、`InvokeTestHook` 调用点守恒 | E4/E6 |
| 崩溃点钩子丢失/重复 | 12 处 = node 3 + replication 9，8 类钩子逐类守恒；`crash_points_test` 28 点全量绿 | E6f/E6g + §5 |
| 时序/常量变化 | 零变化：`heartbeat_ms_` / `election_timeout_ms_` / 10s propose deadline / 2s read 等待等文本未动 | 逐字节等价 |
| 链接 / ODR | 同一 `RaftNode` 类定义分散在 4 个 TU，声明仍在唯一 `raft_node.h`；无内联/静态函数外泄 | WSL + Windows 双平台链接通过 |
| 行为回归 | 14 target 125 用例全绿 + TSan 3×5 全绿 + 28 崩溃点全量 | §5 |
| 回滚 | 一条命令（`rollback.sh --yes`）：还原 3 文件 + 删 2 个新文件 | [`MANIFEST.md`](MANIFEST.md) §3 |

## 9. 未做 S7（显式边界）

- 不存在 `src/replication/raft_snapshot.cpp`（E1f）；
- `InstallSnapshot` / `SnapshotTermAt` / `SnapshotBaseIndex` / `CompactRaftLog` / `OnHigherTerm` /
  `OnSnapshotSent` / `AdoptLeader` / `InstallBase` / `FenceInstall` / `InstallFenced` /
  `InstallFenceReason` 定义**仍在** `raft_node.cpp`（E8，11 项）；
- `raft_node.cpp` 610 行是 S6 中间态：S7 搬走快照 11 个定义（约 170+ 行）后回到 49b 最终
  ≤550 行目标（方案估算 ~470）；本步新增的 2 个 raft 文件已满足 ≤550；
- 未改 `scripts/`、测试、`ci.sh`、`tcp_transport.h` / `raft_node.h` / `version.h` / 消息头；未做 S8/S9
  （CMake 分组整理 / 文档锚点更新）。

## 10. 证据索引

- 备份与回滚：[`artifacts/rollback/P1_S6_20261202/`](.)（[`MANIFEST.md`](MANIFEST.md)、`SHA256SUMS`、
  `FILELIST.tsv`、`_meta/rollback.sh`）
- 机械拆分：[`_meta/apply_s6_split.py`](_meta/apply_s6_split.py) + [`apply_s6_split.log`](_meta/apply_s6_split.log)
- 等价性：[`_meta/s6_equiv.py`](_meta/s6_equiv.py) + [`evidence/s6_equiv.log`](_meta/evidence/s6_equiv.log)
  + [`evidence/function_equivalence.tsv`](_meta/evidence/function_equivalence.tsv)
- 行数/token：[`evidence/state_before.txt`](_meta/evidence/state_before.txt) /
  [`state_after.txt`](_meta/evidence/state_after.txt) /
  [`token_accounting.txt`](_meta/evidence/token_accounting.txt) / [`moved_functions.tsv`](_meta/moved_functions.tsv)
- diff：[`_meta/raft_node.diff`](_meta/raft_node.diff) / [`cmake.diff`](_meta/cmake.diff) /
  [`raft_node_h.diff`](_meta/raft_node_h.diff)（0 字节 = 零改动）
- 构建/测试/门禁/Windows/TSan 日志：`_meta/evidence/`（见 `MANIFEST.md` §4 表）
