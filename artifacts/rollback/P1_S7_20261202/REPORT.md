# P1-S7 完成报告 — raft 快照拆分（49b §3.9）

> **结论**：**PASS**。`raft_node.cpp` 中**剩余 11 个快照定义**（`InstallSnapshot` +
> `SnapshotTermAt` / `SnapshotBaseIndex` / `CompactRaftLog` / `OnHigherTerm` / `OnSnapshotSent` /
> `AdoptLeader` / `InstallBase` / `FenceInstall` / `InstallFenced` / `InstallFenceReason`）已机械搬入
> **新增 `src/replication/raft_snapshot.cpp`（227 行）**；**函数体逐字节 + 逐 token 相等**（11/11）；
> `raft_node.cpp` **只删 3 段共 185 行、零插入、零改写**（610 → **425 行**，达到 49b「raft 主文件
> ≤550 行」目标）；`raft_node.h` **零 diff**；`raft_node_internal.h` **零改动**（S7 无需新增共享声明）；
> CMake +3 行（2 注释 + 1 源）。**等价性 144/144 项 PASS**；WSL 构建 `replicationd / raftctl /
> bustub-replica` RC=0、8 个测试 target RC=0；**9 次测试运行 = 90 PASS / 3 SKIP / 0 FAIL**
> （含 `chunked_snapshot_test` / `snapshot_atomicity_test` / `install_atomicity_test` /
> `recovery_determinism_test` / `crash_points_test` I-7 过滤 + 全量 28 崩溃点）；
> TSan 2 target ×5 轮 **0 告警**；`verify_dir1.sh --static-only` **PASS（6/0，与 P1-S6 after
> 日志逐字节相同）**；`verify_phase6 / check_layers / lint_docs / clang-format` 全 PASS；
> Windows MinGW `bustub_replication` 编译 RC=0。**未做 S8/S9**。回滚脚本经真实执行验证，重放拆分
> 后 3 文件 sha256 与首轮完全相同（确定性）。

| 项 | 值 |
|---|---|
| 阶段 | P1（49b）**S7：raft 快照** |
| 基线 | `artifacts/rollback/P1_S7_20261202/`（P1-S6 after，3 文件备份，`sha256sum -c` 3/3 OK） |
| before `raft_node.cpp` | 610 行 / 25589 B / 3496 tokens / sha256 `350ba246…` |
| after `raft_node.cpp` | **425 行** / 16775 B / 2464 tokens / sha256 `32483bd0…`（−185 行，删除率 30.3%） |
| 新 `raft_snapshot.cpp` | **227 行** / 10648 B / 1087 tokens / sha256 `7e1e22b8…`（11 个定义） |
| 被搬函数体 | **11 个 / 174 行 / 1032 tokens / 8803 B**（清单 = 49b §3.9） |
| 等价性 | **144/144 检查 PASS**；11/11 函数体逐字节 + 逐 token + 锁 token 相等；调用点 / 锁 token 全集守恒 |
| 构建 | WSL `replicationd raftctl bustub-replica` RC=0（6 步，含重配置）；8 测试 target RC=0 |
| 测试 | **9 次运行 / 90 PASS / 3 SKIP / 0 FAIL**；TSan 2 target ×5 轮 PASS、0 告警 |
| 门禁 | `verify_dir1.sh --static-only` **PASS 6/0**（与 S6 after 逐字节相同）；phase6/layers/docs/format 绿 |
| Windows | MinGW 13.2.0 `bustub_replication` RC=0（`raft_snapshot.cpp.obj` / `raft_node.cpp.obj` 实际重编） |
| 回滚 | 一条命令：`bash artifacts/rollback/P1_S7_20261202/_meta/rollback.sh --yes`（已实测） |

---

## 1. 依据与边界

- **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.9（S7）](../../../docs/整合/_drafts/49b_readability_p1.md)
  与 §2.3 迁移映射表：新增 `raft_snapshot.cpp`，搬 `InstallSnapshot` + `SnapshotTermAt` /
  `SnapshotBaseIndex` / `CompactRaftLog` / `OnHigherTerm` / `OnSnapshotSent` / `AdoptLeader` /
  `InstallBase` / `FenceInstall` / `InstallFenced` / `InstallFenceReason`（共 11 个）。
- **"以清单为准"口径**：任务书提到的 `TakeSnapshot` / `InstallSnapshotChunk` / `SendSnapshotToPeer`
  是 **`ReplicaServer` 的成员**，S3（49b §3.5）已随 `ReplicaServer` 拆到
  `src/replication/replica_server.cpp`（`SnapshotService::TakeSnapshot` 在 `snapshot_service.cpp`），
  **从未在 `raft_node.cpp` 定义**（本步前后 `raft_node.cpp` 均无这些名字的定义；见 §3.3 校验）。
  本步按 49b §3.9 的 11 个定义执行；`InstallSnapshot`（RaftNode 的 v1 安装协议）在清单内，已搬。
- **留在 `raft_node.cpp`（49b §2.3：S5e 访问器 / 观测 / 配置 / 纯函数）**：`Latch` / `ApplyLatch` /
  `ApplyMutex` / `ClusterSize` / `PersistErrors` / `ApplyErrors` / `WalBaseIndex` / `LeaseReads` /
  `LeaseFallbacks` / `MetricRefs` / `ClusterPorts` / `FollowerLagEntries` / `Transport` /
  `SetTransportLocked`，以及 lease/配置/观测与 3 个纯函数（E6c 逐项校验）。
- **纯移动原则（§3.0 / §4.8）**：函数体逐字节截取（`apply_s7_split.py` 按固定行号切块 + 自检 35 项，
  不经过手工编辑）；新文件只含 banner/文件头注释/include/namespace/`using` + 从原文件逐字截取的文本；
  `raft_node.cpp` 侧**只有删除**。
- **无需新增共享声明**：11 个定义都是 `RaftNode` 成员函数，声明已唯一存在于冻结的 `raft_node.h`；
  跨 TU 共享的 `InvokeTestHook` 模板 S4 已在 `raft_node_internal.h`。故本步 `raft_node_internal.h`
  零改动（与任务书"共享声明放 raft_node_internal.h（如需要）"一致：不需要）。
- **本次范围**：S7 一步。**未做 S8/S9**：未做 CMake 分组整理/format 收尾、未更新
  `scripts/run_project_step_by_step.py` / `48b_readme_code_map.md` / `36_系统总体结构.md` 等文档锚点；
  `ci.sh`、`verify_dir1.sh`、测试、其余冻结文件全部未改（E1e 15 个冻结文件 sha256 校验）。

---

## 2. 改动面

| 文件 | before | after | 变化 |
|---|---|---|---|
| `src/replication/raft_node.cpp` | 610 行 / 25589 B / 3496 tokens / `350ba246…` | **425 行** / 16775 B / 2464 tokens / `32483bd0…` | **−185 行 / +0 行**（3 段纯删除） |
| `src/replication/raft_snapshot.cpp` | — | 227 行 / 10648 B / 1087 tokens / `7e1e22b8…` | **新增**：被搬 174 行函数体 + 脚手架 43 行 |
| `src/replication/CMakeLists.txt` | 120 行 / 5771 B / `ebc67e51…` | 123 行 / 5983 B / `20cfa1e8…` | **+3 行**（2 注释 + `raft_snapshot.cpp`） |
| `src/include/replication/raft_node.h` | 889 行 / 50003 B / `5a0309f1…` | 889 行 / 50003 B / `5a0309f1…` | **零 diff**（61 条兼容 API 门禁自动过） |
| `src/replication/raft_node_internal.h` | `44d21521…` | `44d21521…` | 未改（S4 的 `InvokeTestHook` 模板已够用） |
| 其余 S1–S6 冻结文件（15 个） | — | — | 未改（E1e 逐项 sha256 校验） |

### 2.1 `raft_node.cpp` 的改动是"纯删除"

- 删除段（1-based 含端点）：
  - **308-386**（79 行）= `InstallSnapshot`（308-385）+ 其后 1 个分隔空行；
  - **399-414**（16 行）= `SnapshotTermAt` + `SnapshotBaseIndex` + `CompactRaftLog` + 尾随空行；
  - **420-509**（90 行）= `OnHigherTerm` / `OnSnapshotSent` / `AdoptLeader` / `InstallBase` /
    `FenceInstall` / `InstallFenced` / `InstallFenceReason` + 尾随空行。
- 合计 185 行。`apply_s7_split.py` 自检 + `s7_equiv.py` E2 双重证明：**after == before − 3 段**
  （按原位插回被删段后逐字节还原）；`difflib` 显示**只有 3 处 `delete`，0 处 `replace`/`insert`**；
  `diff -u` 只有 2 个 hunk（第二段与第三段被中间 5 行保留代码合并在同一 hunk）、
  **185 行删除 / 0 行新增**（[`_meta/raft_node.diff`](_meta/raft_node.diff)）。
- 保留段全部未变：余下 59 个 `RaftNode` 定义（S5e 访问器 / 观测 / 配置 / lease / 纯函数）、
  include 块、段横幅逐字未动。

### 2.2 逐函数映射（before 行号 = P1-S6 after 工作区，1-based 含端点）

| # | 函数 | before 行 | 行数 | tokens | after 去向（`raft_snapshot.cpp`） |
|---:|---|---:|---:|---:|---|
| 1 | `InstallSnapshot` | 308-385 | 78 | 472 | 42-119 |
| 2 | `SnapshotTermAt` | 399-403 | 5 | 38 | 121-125 |
| 3 | `SnapshotBaseIndex` | 405-408 | 4 | 25 | 127-130 |
| 4 | `CompactRaftLog` | 410-413 | 4 | 25 | 132-135 |
| 5 | `OnHigherTerm` | 420-429 | 10 | 44 | 137-146 |
| 6 | `OnSnapshotSent` | 431-438 | 8 | 88 | 148-155 |
| 7 | `AdoptLeader` | 440-456 | 17 | 68 | 157-173 |
| 8 | `InstallBase` | 458-486 | 29 | 156 | 175-203 |
| 9 | `FenceInstall` | 488-501 | 14 | 72 | 205-218 |
| 10 | `InstallFenced` | 503 | 1 | 21 | 220 |
| 11 | `InstallFenceReason` | 505-508 | 4 | 23 | 222-225 |
| — | **合计** | — | **174** | **1032** | — |

> 逐函数明细见 [`_meta/evidence/function_equivalence.tsv`](_meta/evidence/function_equivalence.tsv)；
> before → after 行号 / token / bytes 映射见 [`_meta/evidence/moved_functions.tsv`](_meta/evidence/moved_functions.tsv)。

### 2.3 `raft_snapshot.cpp` 结构与单 TU include 集

- 文件头：BusTub banner + 10 行 `P1-S7（49b §3.9）` 定位注释（WHY：v1 安装三阶段 + SnapshotContext
  回调 + FENCE 一组语义集中可见；指出 `InstallBase` WAL reset 失败 → `FenceInstall` 的 R-SNAP-03/04
  路径就在本文件）；不含阶段之外的新说明。
- 定义顺序 = before 文件出现顺序（D6：同文件定义顺序不变）。
- include 集（编译驱动：删到"再删就编译失败"为止）：
  - `replication/raft_node.h`；
  - `<algorithm>`（`std::max`）/ `<cstddef>`（`std::size_t`）/ `<mutex>`（`std::scoped_lock`）/
    `<string>`（`std::string` / `std::to_string`）；
  - `raft_node_internal.h`（`InvokeTestHook`，本文件 3 处调用）；
  - `replication/log.h`（`Logger::Event`）、`raft_messages.h`（`SnapshotRequest/Reply`）、
    `snapshot_file.h`（`SnapshotFile::Write`）、`snapshot_service.h`（`SnapshotService::SetPosition`）、
    `state_machine_host.h`（`HasStateMachine/Reset/Apply`）、`wal_writer.h`（`ResetAtBase`）。
- `clang-format 19.1.5 --dry-run --Werror` 干净；`format_check.sh --files` PASS（新增文件必须 clean）。

---

## 3. 等价性证明（[`_meta/s7_equiv.py`](_meta/s7_equiv.py)，**144/144 PASS**）

| 组 | 检查内容 | 结果 |
|---|---|---|
| E1 | before 副本 / CMake / `raft_node.h` sha256 = 登记基线；15 个 S1–S6 冻结文件哈希不变；`raft_snapshot.cpp` 存在 | PASS |
| E2 | `raft_node.cpp` after == before − 3 段（插回逐字节还原）；行数账 610−185=425；diff 只有 3 处 delete（0 replace/insert）；删除行合计 185 | PASS |
| E3 | **11/11 定义**「签名→右花括号」**逐字节 + 逐 token + 逐函数锁 token 相等**；每个定义恰好 1 处且只在 `raft_snapshot.cpp`；11 个 before 行号与清单逐项一致 | PASS |
| E4 | **调用点守恒**：11 个函数名 + `StepDownLocked` / `BecomeFollowerLocked` / `PersistHardStateLocked` / `ApplyCommitted` / `MonotonicNow` / `install_fenced_` / `install_fence_reason_` / `persist_errors_` 的 token 出现次数 before == after；锁 token 全集守恒（`scoped_lock=38, latch_=38, apply_latch_=2, apply_mutex_=1`） | PASS |
| E5 | CMake 恰 +3 行（2 注释 + 1 源）；删新增 3 行后逐字节还原 before | PASS |
| E6 | §3.9 内容边界：11 个定义在 snapshot；21 个 S5e 访问器/观测/配置/纯函数仍在 `raft_node.cpp`；`on_install_stage` 3 处随 `InstallSnapshot` 搬入；全树 `InvokeTestHook` 调用点 14 = snapshot 3 + replication 9 + apply 2 | PASS |
| E7 | token 账：before 3496 == after node 2464 + 被删段 1032；被删段 == 11 函数体 tokens；snapshot 1087 = 被搬 1032 + 脚手架 55；行数 610 = 425 + 185 | PASS |
| E8 | S6 不回退：`raft_replication.cpp` / `raft_read.cpp` 冻结哈希不变；6 个 S6 定义仍在各自文件 | PASS |
| E9 | S5 不回退：`raft_election.cpp` 冻结哈希不变；10 个选举定义仍在 election 文件 | PASS |
| E10 | 定义守恒：before 70 == raft_node 59 + raft_snapshot 11 | PASS |

**"纯移动"的最强证据**：`raft_node.cpp` 的 `diff -u` 只有删除行（185 行），没有任何新增/改写行；
被搬文本逐字节来自 before 文件；11 个定义在 before/after 两侧 token 序列完全相等；全文件锁 token
计数在拆分前后完全相等（`scoped_lock 38 / latch_ 38 / apply_latch_ 2 / apply_mutex_ 1`）。

### 3.1 内容边界校验（本步不该动的东西）

- **`ReplicaServer` 侧快照入口**（`TakeSnapshot` / `InstallSnapshotChunk` / `SendSnapshotToPeer`）：
  S3 已在 `replica_server.cpp`，本步未动（冻结哈希）。
- **崩溃点钩子**：`InstallSnapshot` 的 3 个 `on_install_stage`（doc34 I-7 三阶段：内存 base 重置后 /
  SnapshotFile 落盘后 / WAL reset 后）**随函数逐字搬入**，调用点顺序与编号不变；`crash_points_test`
  I-1..I-7 过滤 + 全量 28 点全绿（§5）。
- **锁序**：`InstallSnapshot` 的"先查 fence（锁外）→ `apply_latch_` → `latch_` 短临界区"、
  `InstallBase` 的"WAL reset 在 `latch_` 之外、成功后才推进内存 base"、`FenceInstall` 的
  "CAS 后短锁写 reason" 全部逐字节未改（逐函数锁 token 相等）。
- **`SnapshotService` 交互**：`SetPosition` / `Reset` / `Apply` / 指标 `install_snapshots_total->Inc()`
  调用点未变（E4/E6）。

---

## 4. Linux 构建（WSL，`build-linux`）

| 命令 | 结果 | 日志 |
|---|---|---|
| `cmake --build build-linux -j16 --target replicationd raftctl bustub-replica` | **RC=0**；`raft_snapshot.cpp.o` / `raft_node.cpp.o` 实际重编（touch 后，证明真实参与编译），`libbustub.a` 与 3 个可执行文件链接（6 步：2 编译 + 1 静态库 + 3 链接；CMake 重配置在前一轮构建已完成） | [`_meta/evidence/build_linux.log`](_meta/evidence/build_linux.log) |
| `cmake --build build-linux -j16 --target snapshot_test snapshot_state_test chunked_snapshot_test snapshot_atomicity_test install_atomicity_test recovery_determinism_test compaction_test crash_points_test` | **RC=0**；8 个 target 链接成功 | [`_meta/evidence/build_linux_tests.log`](_meta/evidence/build_linux_tests.log) |
| `cmake --build build-tsan -j16 --target chunked_snapshot_test snapshot_atomicity_test` | **RC=0**；TSan 下两个源码实际重编 | [`_meta/evidence/build_tsan.log`](_meta/evidence/build_tsan.log) |

## 5. 测试（WSL，直接跑 `build-linux/test/<target>`）

| # | target | 用例 | 结果 | 日志 |
|---:|---|---:|---|---|
| 1 | `snapshot_test` | 1 | **PASS 1** | [`run_snapshot_test_linux.log`](_meta/evidence/run_snapshot_test_linux.log) |
| 2 | `snapshot_state_test` | 10 | **PASS 10** | [`run_snapshot_state_test_linux.log`](_meta/evidence/run_snapshot_state_test_linux.log) |
| 3 | `chunked_snapshot_test`（任务必需） | 9 | **PASS 9** | [`run_chunked_snapshot_test_linux.log`](_meta/evidence/run_chunked_snapshot_test_linux.log) |
| 4 | `snapshot_atomicity_test`（任务必需） | 10 + 1 skip | **PASS 10 / SKIP 1** | [`run_snapshot_atomicity_test_linux.log`](_meta/evidence/run_snapshot_atomicity_test_linux.log) |
| 5 | `install_atomicity_test`（任务必需） | 9 + 1 skip | **PASS 9 / SKIP 1** | [`run_install_atomicity_test_linux.log`](_meta/evidence/run_install_atomicity_test_linux.log) |
| 6 | `recovery_determinism_test`（任务必需） | 7 | **PASS 7** | [`run_recovery_determinism_test_linux.log`](_meta/evidence/run_recovery_determinism_test_linux.log) |
| 7 | `compaction_test`（§3.9 追加；WAL GC × 快照 base） | 4 | **PASS 4** | [`run_compaction_test_linux.log`](_meta/evidence/run_compaction_test_linux.log) |
| 8 | `crash_points_test --gtest_filter=CrashPointsTest.I*`（I-7 安装阶段） | 7 | **PASS 7** | [`run_crash_points_test_I_filter_linux.log`](_meta/evidence/run_crash_points_test_I_filter_linux.log) |
| 9 | `crash_points_test`（**全量 28 崩溃点**） | 34（33+1 skip） | **PASS 33 / SKIP 1** | [`run_crash_points_test_linux.log`](_meta/evidence/run_crash_points_test_linux.log) |
| — | **合计** | — | **PASS 90 / SKIP 3 / FAIL 0** | [`run_tests_summary.txt`](_meta/evidence/run_tests_summary.txt) |

- 2 个 skip 是 child-only 守护用例（`snapshot_atomicity_test` / `install_atomicity_test` 各 1，
  与 P0/S4 口径一致），`crash_points_test` 的 1 个 skip 是 `ChildCrashWorkload` 守护用例（与 S6
  逐项相同）；`crash_points_test` 全量输出与 S6 after 日志**结果逐项相同**（剥离时间戳后仅耗时
  1139 ms → 1197 ms 与追加的 `RC=0` 行不同：33 PASS / 1 SKIP + 同一条 crash-harness 提示）。
- I 过滤器 7 个用例 = I-1..I-7（含 I-7 `CrashV1InstallAfterResetBeforeWalReset`，正是本步
  `InstallSnapshot` 三阶段钩子所在路径；7 个用例名为 `I1_…`..`I7_…`，已用 `--gtest_list_tests` 核对）。

## 6. TSan（49b §3.9：`chunked_snapshot_test` / `snapshot_atomicity_test`）

- 构建 `build-tsan`（`-fsanitize=thread -g -O1`）RC=0（[`build_tsan.log`](_meta/evidence/build_tsan.log)）。
- 运行 `--gtest_repeat=5 --gtest_brief=1`：

| target | 轮数 | 用例 | 结果 | ThreadSanitizer 告警 |
|---|---:|---:|---|---:|
| `chunked_snapshot_test` | 5 | 9/轮 | PASS ×5（45 例次） | **0** |
| `snapshot_atomicity_test` | 5 | 10 PASS + 1 SKIP / 轮 | PASS ×5（50 PASS + 5 SKIP） | **0** |

判据：两个日志均 0 个 `WARNING: ThreadSanitizer`（[`run_tsan_summary.txt`](_meta/evidence/run_tsan_summary.txt)）。

## 7. 静态门禁

| 门禁 | 结果 | 说明 |
|---|---|---|
| `bash scripts/linux/verify_dir1.sh --static-only` | **PASS（6 PASS / 0 FAIL，RC=0）** | 输出与 P1-S6 after **逐字节相同**（[`static_gates_vs_s6_compare.txt`](_meta/evidence/static_gates_vs_s6_compare.txt)）；61 API 读 `raft_node.h` 零 diff 自动过 |
| `bash scripts/linux/verify_phase6.sh --static-only` | **PASS（4 checks，RC=0）** | 与 S6 after 逐字节相同 |
| `bash scripts/linux/check_layers.sh` | **PASS（RC=0）** | `[layers] ok：core 不依赖 test harness；下层不依赖 bustub_replica/*` |
| `python3 scripts/lint_docs.py` | **PASS（92 个文件，RC=0）** | 链接/围栏/符号引用通过 |
| `format_check.sh --files raft_node.cpp raft_snapshot.cpp` | **PASS（RC=0）** | clang-format 19.1.5 |
| `format_check.sh`（ratchet 全量） | **RC=1（既有 debt，非本步新增）** | 失败清单与 P1-S6 **逐项相同**（4 个未改的 `src/include/bustub_replica/*.h` 既有 debt）；本步 2 个改动/新增文件均不在失败清单 |

## 8. Windows 编译（MinGW，`build/`）

- `cmake --build build -j8 --target bustub_replication`（先删 2 个受影响 `.obj` 强制重编）→ **RC=0**
- 日志确认实际编译：`raft_snapshot.cpp.obj`、`raft_node.cpp.obj`
  （[`evidence/build_windows_bustub_replication.log`](_meta/evidence/build_windows_bustub_replication.log)）。
- 工具链：cmake 3.31.6-msvc6 / MinGW g++ 13.2.0（[`evidence/env.txt`](_meta/evidence/env.txt)）。

## 9. 风险与回滚

| 风险 | 评估 | 处理 |
|---|---|---|
| 锁序 / 临界区变化 | **零代码变化**：11/11 函数体逐字节未改；锁 token 全集守恒（38/38/2/1） | E3/E4 |
| 崩溃点钩子丢失/重复 | 零变化：`on_install_stage` 3 处随 `InstallSnapshot` 搬入；全树 `InvokeTestHook` 14 处守恒 | E6f/E6g/E6h + §5/§6 |
| 快照安装语义（FENCE / base 推进 / WAL reset 次序） | 零变化：`InstallBase` / `FenceInstall` / `InstallFenced` / `InstallFenceReason` 逐字节同文件可见 | E3 + 测试 `install_atomicity_test` / `crash_points_test` I 组 |
| link / ODR | 同一 `RaftNode` 类定义分散在 5 个 TU，声明仍唯一在 `raft_node.h`；无内联/静态函数外泄 | WSL + Windows 双平台链接通过 |
| 行为回归 | 90 PASS / 3 SKIP / 0 FAIL + TSan 2×5 | §5/§6 |
| 回滚 | 一条命令（`rollback.sh --yes`）：还原 3 文件 + 删 1 个新文件；**已实测执行**（[`rollback_execute.log`](_meta/evidence/rollback_execute.log)），回滚后哈希 3/3 OK；随后重放 `apply_s7_split.py`，3 文件 sha256 与首轮**完全相同**（确定性，见 §10） | [`MANIFEST.md`](MANIFEST.md) §3 |

### 9.1 已知保留项（有意不做）

- `raft_node.cpp` 中 S4 引入的 `using raft_internal::InvokeTestHook;` 与 `raft_node_internal.h` include
  在 S7 后**已无调用点**（3 个调用点全部随 `InstallSnapshot` 搬走），但**本步不删**：
  ① 保持 `raft_node.cpp` diff 严格等于"3 段纯删除"，等价性证明最强；② 49b §2.7 规定 P1 不主动
  改段注释/文件头，死声明清理留给 P2（raft 内部头收敛）一次做；③ 不影响编译、门禁与行为。
- S5e 段横幅（387-391）文字仍含"…快照回调收敛到本段"的历史描述：属带阶段号的历史标注，
  按 49b §2.7"阶段号留在原处、P1 不动"保留。

## 10. 回滚/重放确定性

- `bash _meta/rollback.sh --yes` 实测：3 文件还原 + 删除 `raft_snapshot.cpp`，回滚后哈希校验 3/3 OK
  （[`rollback_execute.log`](_meta/evidence/rollback_execute.log)）。
- 随后重放 `apply_s7_split.py`（自检 35 项全 PASS，[`apply_s7_split.log`](_meta/apply_s7_split.log)），
  产出哈希与首轮完全一致：
  `raft_node.cpp 32483bd0…` / `raft_snapshot.cpp 7e1e22b8…` / `CMakeLists.txt 20cfa1e8…`
  （[`after_files.sha256`](_meta/after_files.sha256)）。
- 最终工作区状态在重放后重新跑完 §4–§8 全套（构建 / 测试 / TSan / 门禁 / Windows），结论不变。

## 11. 未做 S8/S9（显式边界）

- **未做 S8**：未做 CMake 源列表分组/排序整理（只在 `raft_read.cpp` 后按既有风格插入 3 行）、
  未做 format 收尾（新文件创建时即 `clang-format` 干净）。
- **未做 S9**：未更新 `scripts/run_project_step_by_step.py` 的 `DEBUG_VIEWS` 锚点、未更新
  `48b_readme_code_map.md` / `36_系统总体结构.md` / `00_总纲.md` 的文件地图与行号；未跑全量
  `ci.sh` 19 阶段 / 65 target；未做 Windows 65 target 全量构建。
- 未改 `scripts/`、测试、`ci.sh`、`verify_dir1.sh`、`tcp_transport.h` / `raft_node.h` / `version.h` /
  消息头。

## 12. 证据索引

- 备份与回滚：[`artifacts/rollback/P1_S7_20261202/`](.)（[`MANIFEST.md`](MANIFEST.md)、`SHA256SUMS`、
  `FILELIST.tsv`、`_meta/rollback.sh` + [`rollback_execute.log`](_meta/evidence/rollback_execute.log)）
- 机械拆分：[`_meta/apply_s7_split.py`](_meta/apply_s7_split.py) + [`apply_s7_split.log`](_meta/apply_s7_split.log)
- 只读结构分析：[`_meta/analyze_blocks.py`](_meta/analyze_blocks.py)
- 等价性：[`_meta/s7_equiv.py`](_meta/s7_equiv.py) + [`evidence/s7_equiv.log`](_meta/evidence/s7_equiv.log)
  + [`evidence/function_equivalence.tsv`](_meta/evidence/function_equivalence.tsv)
- 行数/token：[`evidence/state_before.txt`](_meta/evidence/state_before.txt) /
  [`state_after.txt`](_meta/evidence/state_after.txt) / [`token_accounting.txt`](_meta/evidence/token_accounting.txt)
  / [`moved_functions.tsv`](_meta/evidence/moved_functions.tsv)
- diff：[`_meta/raft_node.diff`](_meta/raft_node.diff) / [`cmake.diff`](_meta/cmake.diff) /
  [`raft_node_h.diff`](_meta/raft_node_h.diff)（0 字节 = 零改动）
- 构建/测试/TSan/门禁/Windows 日志：`_meta/evidence/`（见 [`MANIFEST.md`](MANIFEST.md) §4 表）
