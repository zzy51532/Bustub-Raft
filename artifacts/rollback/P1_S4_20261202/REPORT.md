# P1-S4 完成报告 — raft 内部头 + 持久化/恢复/apply 拆分（49b §3.6）

> **结论**：**PASS**。`raft_node.cpp` 中 **10 个成员函数定义**（9 个持久化/启动恢复 + `ApplyCommitted`）
> 已机械搬入 `raft_recovery.cpp` / `raft_apply.cpp`；`InvokeTestHook` 模板从匿名命名空间搬入
> `raft_node_internal.h`（`bustub::replication::raft_internal`）；`raft_node.cpp` 只删 410 行、
> 插 4 行（内部头 include + using 3 行），其余 86 个定义与全部段注释一字未动；`raft_node.h` **零 diff**；
> CMake 加 2 个源。等价性 **60/60** 项 PASS（**10/10 函数体逐字节 + 逐 token 相等**、锁 token 逐函数相等、
> raft_node.cpp 行列重建、token 守恒）。WSL 构建 3 个 target + 4 个必需测试全绿（**65 用例：63 PASS / 2 SKIP / 0 FAIL**），
> 追加 6 个 target + 过滤回归 **46 用例：43 PASS / 3 SKIP**；Windows `bustub_replication` 编译通过；
> `verify_dir1.sh --static-only` **PASS（6/0，before/after 逐字节相同）**；`check_layers`/`lint_docs` PASS；
> 新文件 clang-format 19.1.5 干净，ratchet 红名单与 P1-S3 逐项相同（14 个既有 debt，无新增）。
> **未做 S5**（`raft_election.cpp` 等不存在，选举/复制/读/快照定义仍在 `raft_node.cpp`）。

| 项 | 值 |
|---|---|
| 阶段 | P1（49b）**S4：raft 内部头 + 持久化/恢复/apply 拆分** |
| 基线 | `artifacts/rollback/P1_S4_20261202/`（P1-S3 after，3 文件备份，`sha256sum -c` 3/3 OK） |
| before `raft_node.cpp` | 2148 行 / 100077 B / 12418 tokens / sha256 `48f83422…` |
| after `raft_node.cpp` | **1742 行** / 79329 B / 9995 tokens / sha256 `ebf29ffc…` |
| 新 `raft_recovery.cpp` | 355 行 / 17320 B / 2091 tokens / sha256 `cc2a9d2e…`（**9 个定义**） |
| 新 `raft_apply.cpp` | 120 行 / 6013 B / 430 tokens / sha256 `3310a914…`（**1 个定义**） |
| 新 `raft_node_internal.h` | 44 行 / 1769 B / 49 tokens / sha256 `44d21521…`（`InvokeTestHook` 模板） |
| 被搬函数 | **10 个** = 9（recovery）+ 1（apply）；函数体 385 行 / 20442 B / 2392 tokens |
| 等价性 | **60/60 检查 PASS**；10/10 函数体逐字节 + 逐 token；锁 token 逐函数相等；重建/守恒 PASS |
| 测试 | 必需 4 target **65 用例（63 PASS / 2 SKIP / 0 FAIL）**；追加 **46 用例（43 PASS / 3 SKIP / 0 FAIL）** |
| 门禁 | `verify_dir1.sh --static-only` **PASS**（6/6，before/after 逐字节相同）；layers/docs/format 绿 |
| 回滚 | 一条命令：`bash artifacts/rollback/P1_S4_20261202/_meta/rollback.sh --yes` |

---

## 1. 依据与边界

- **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.6（S4）](../../../../docs/整合/_drafts/49b_readability_p1.md)：
  新增 `raft_node_internal.h`，把 `raft_node.cpp:43-56` 的 `InvokeTestHook` 模板搬入、删匿名命名空间；
  新增 `raft_recovery.cpp`（`PersistTermVoteLocked`…`RecoverFromWal`…`FinishRecovery`）、
  `raft_apply.cpp`（`ApplyCommitted`）；从 `raft_node.cpp` 删除对应定义；CMake 加源；**不做 S5**。
- **纯移动原则（§3.0 / §4.8 白名单）**：只搬定义、不改 token、不改调用点、不改锁序；
  函数体逐字节截取（`apply_s4_split.py` 按行号切块，不经过手工编辑）；新文件只含
  namespace 开闭 + include + using + 从原文件逐字截取的文本。
- **允许的预期差异**：D1 include 块（新文件自带）、D2 匿名空间 → `raft_internal` 命名空间包裹
  （模板跨 TU 单一定义）、D6 跨文件定义顺序不比较。`raft_node.cpp` 侧只做「删 2 块 + 插 4 行」。
- **本次范围**：S4 一步。**未做 S5–S7**（election / replication / read / snapshot 拆分）与 S8（CMake 分组重排）、
  S9（文档/脚本锚点更新）；`raft_node.cpp` 段注释原样保留（纯移动纪律，统一清理留给 S8/S9）。
- **平台**：WSL Ubuntu 26.04（g++ 15.2.0 / cmake 4.2.3 / Ninja；构建 + 测试 + 静态门禁）、
  Windows MinGW 13.2.0（`bustub_replication` OBJECT 编译）。

---

## 2. 改动面

| 文件 | before | after | 变化 |
|---|---|---|---|
| `src/replication/raft_node.cpp` | 2148 行 / 100077 B / 12418 tokens / `48f83422…` | **1742 行** / 79329 B / 9995 tokens / `ebf29ffc…` | **−410 行 +4 行**（删匿名空间 15 行、持久化/恢复/apply 块 395 行；插内部头 include 1 行 + using 3 行） |
| `src/replication/raft_recovery.cpp` | — | 355 行 / 17320 B / 2091 tokens / `cc2a9d2e…` | **新增**：脚手架 44 行 + 被搬块原文 311 行（9 个定义） |
| `src/replication/raft_apply.cpp` | — | 120 行 / 6013 B / 430 tokens / `3310a914…` | **新增**：脚手架 37 行 + 被搬块原文 83 行（1 个定义） |
| `src/replication/raft_node_internal.h` | — | 44 行 / 1769 B / 49 tokens / `44d21521…` | **新增**：`#pragma once` + `namespace raft_internal` + 模板原文 12 行 |
| `src/replication/CMakeLists.txt` | 109 行 / 5033 B / `f555952f…` | 113 行 / 5288 B / `eed35c5b…` | **+4 行**（2 注释 + `raft_recovery.cpp` + `raft_apply.cpp`） |
| `src/include/replication/raft_node.h` | 889 行 / 50003 B / `5a0309f1…` | 889 行 / 50003 B / `5a0309f1…` | **零 diff**（61 条兼容 API 门禁自动过） |
| `scripts/linux/verify_dir1.sh` | `2ffd42bc…` | `2ffd42bc…` | **未改** |

### 2.1 `raft_node.cpp` 的改动是"只删 + 只插 4 行"（`_meta/raft_node.diff`）

- 行多重集差分（E2c/E2d，独立于 difflib 对齐）：
  - **新增行恰好 4 行** = `#include "replication/raft_node_internal.h"` + 2 行 using 注释 + `using raft_internal::InvokeTestHook;`；
  - **删除行恰好 410 行** = before 第 43-57 行（匿名空间 15 行）+ 第 319-713 行（持久化/恢复/apply 块 395 行）。
- **逐字节重建**（E2a）：`after == before 删上述 2 块 + 在对应位置插入 4 行`，完全相等（0 行代码改写）。
  unified diff 中匿名空间删除与 using 插入在同一位置，呈现为一处 `15→3` 的 hunk（本质是 delete+insert）；
  其余为 `insert 1 行`（include）与 `delete 395 行`。
- 保留段全部未变：`SocketHandle`…（S1-S3 产物）之外，`RaftNode` 剩余 86 个定义（含选举/复制/读/快照）、
  其余 include、全部段注释（含第 295-299 行"持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复"横幅）
  一字未动。

### 2.2 逐函数映射（before 行号 = P1-S3 after 工作区）

| before `raft_node.cpp` | 内容 | after 去向 |
|---|---|---|
| 43–57（15 行） | 匿名空间 + `InvokeTestHook` 模板 + 注释 | 模板 44-55 → `raft_node_internal.h:30-41`（`namespace raft_internal` 包裹，逐字）；`namespace {`/`}` 删除 |
| 319–339 / 341–349 | `PersistTermVoteLocked` / `PersistHardStateLocked` | `raft_recovery.cpp:44-64 / 66-74` |
| 351–362 / 364–382 / 384–386 | `LoadHardState` / `CompactWal` / `WalFsyncCount` | `raft_recovery.cpp:76-87 / 89-107 / 109-111` |
| 388–602 | `RecoverFromWal`（215 行 / 1361 tokens） | `raft_recovery.cpp:113-327` |
| 604–607 / 609–617 / 619–628 | `RecoveryDiag` / `FailRecovery` / `FinishRecovery` | `raft_recovery.cpp:329-332 / 334-342 / 344-353` |
| 630–712 | `ApplyCommitted`（83 行 / 377 tokens） | `raft_apply.cpp:37-119` |
| 714–2148 | `InstallSnapshot`、选举/复制/读/快照、指标、纯函数等 **86 个定义** | **留在 `raft_node.cpp`** |

- `raft_node.cpp` 头部：`replication/raft_node_internal.h` include 插在 `raft_messages.h` 之后（字母序正确）；
  `namespace bustub::replication {` 后加 2 行注释 + `using raft_internal::InvokeTestHook;`，
  **其余 12 处调用点逐字不变**。
- `raft_apply.cpp`：`using raft_internal::InvokeTestHook;` 1 行，`ApplyCommitted` 内 2 处调用逐字不变。
- `raft_recovery.cpp`：不调用钩子（与拆分前一致），无 using。

### 2.3 内部头（跨 TU 单一定义）

`raft_node_internal.h` 只做一件事：把原 `raft_node.cpp` 匿名命名空间的
`template <typename Hook, typename... Args> inline void InvokeTestHook(...)` 放进
`bustub::replication::raft_internal`，C++ 模板隐式 inline → 全树单一定义（E4：1 定义 + 2 using + 14 调用）。
不 include `test/support/crash_point.h`（doc33 §1.3 硬边界）；钩子指针仍来自 `RaftDeps::test_hooks`，
默认全 `nullptr`，**生产零行为变化**。

---

## 3. 实现要点（机械搬迁纪律）

1. **纯截取，不重排**：`apply_s4_split.py` 先断言工作区与 before 副本逐字节一致
   （sha256 `48f83422…`）、CMake 与冻结头也在基线，再按行号（44-55 / 319-629 / 630-712）截取块；
   三个新文件只做「文件头/include/using/namespace 脚手架 + 被搬块原文」拼接，函数体不经过任何手工编辑。
2. **行尾保持 LF**：UTF-8 + LF 写盘（脚本拒绝 CRLF）——Windows 上无假 diff。
3. **可重放**：把 3 个改动文件还原成 before 后重跑 `apply_s4_split.py`，产物与
   `_meta/after_files.sha256` **6/6 逐字节一致**（`_meta/apply_s4_split.log`、`_meta/evidence/replay_after_check.log`）。
4. **格式**：3 个新文件 + `raft_node.cpp` 经 `format_check.sh --files`（clang-format 19.1.5）**4/4 clean**；
   全量 ratchet 红名单与 P1-S3 **逐项相同**（14 个既有 debt，无新增；`new=5→7` 只是新增 2 个 clean 源文件）。
5. **CMake 加源**：`bustub_replication` OBJECT 源列表 `raft_node.cpp` 之后 +4 行（2 行注释 + 2 源），
   CMake 自动 reconfigure。
6. **门禁零改动**：`verify_dir1.sh` 一字未改（sha256 `2ffd42bc…`）；`raft_node.h` 零 diff →
   S3/S4 的 61 API 检查自动保持。

---

## 4. 等价性证据（`_meta/s4_equiv.py`，RESULT: PASS，60/60）

原始输出：`_meta/evidence/s4_equiv.log`（= `s4_equiv_final.log`）；逐函数清单：
`_meta/evidence/function_equivalence.tsv`；行号映射：`_meta/moved_functions.tsv`。

| ID | 证据 | 结果 |
|---|---|---|
| E1a–F | before 副本 sha256 = 登记基线；冻结头零 diff；3 个新文件存在；`#pragma once` 恰 1；CMake before 基线 | PASS |
| E2a | `after == before − 第 43-57、319-713 行 + include/using 4 行` **逐字节重建** | PASS |
| E2b | 行数 2148 − 410 + 4 = **1742** | PASS |
| E2c | 相对 before **只新增 4 行**（行多重集差分） | PASS |
| E2d | 相对 before **只删除 410 行**（匿名空间 15 + 持久化/恢复/apply 块 395） | PASS |
| E2e–H | after 无被搬定义残留 / 匿名空间 0 处 / 模板定义 0 处 / include+using 各 1 行 | PASS |
| E3a–D | before **96** 个 RaftNode 定义 → after `raft_node.cpp` **86** + recovery **9** + apply **1** | PASS |
| E3e–F | 被搬定义名字集合 == 49b 清单（无丢失/无新增），before 各恰 1 处 | PASS |
| **E3g** | **10/10 定义函数体逐字节相等** | PASS |
| **E3h** | **10/10 定义函数体逐 token 相等** | PASS |
| E3i–L | 全仓每个被搬函数恰 1 个定义（无重复）；raft_node.cpp 定义数 = 86 | PASS |
| E3m–O | 3 个新文件逐字节包含被搬块原文（319-629 / 630-712 / 44-55） | PASS |
| **E3p** | **10/10 函数体锁 token 计数逐函数相等**（`latch_`/`apply_mutex_`/`apply_latch_`/`std::scoped_lock`/`unique_lock`） | PASS |
| **E3q** | **全仓锁 token 守恒**：before raft_node.cpp == after raft_node.cpp + recovery + apply | PASS |
| E4a–K | `InvokeTestHook`：1 定义（内部头）+ 2 using + **14 调用点**（12 + 2，与拆分前相同）；无 crash_point include | PASS |
| E5a–D | CMake == before + 恰 4 行（逐字节重建）；diff 只有 1 处 insert；raft_node.cpp 仍在源列表 | PASS |
| E6a–F | `verify_dir1.sh` / `tcp_transport.cpp` / wire / socket / ReplicaServer 产物 sha256 全部不变；`raft_node.h` 零 diff | PASS |
| E7a–D | token 守恒：`12418 + 8 = 9995 + 36 + 2015 + 377 + 3`（见 §6） | PASS |
| E8a–D | 未做 S5–S7：4 个未来文件不存在；选举/复制/读/快照定义仍在 raft_node.cpp；S5 明确不搬的 `ResetElectionDeadline`（含 `thread_local rng`）仍在原位 | PASS |

### 4.1 被搬函数规模（10 个）

- **385 行 / 20442 B / 2392 tokens**（函数体，不含块内注释/空行）。
- `RecoverFromWal` 215 行 / 1361 tokens、`ApplyCommitted` 83 行 / 377 tokens、`CompactWal` 19 行 / 157 tokens、
  `PersistTermVoteLocked` 21 行 / 150 tokens、`FinishRecovery` 10 行 / 100 tokens……逐项见 TSV。

---

## 5. 构建证据

### 5.1 Linux（WSL Ubuntu 26.04 / Ninja / RelWithDebInfo / g++ 15.2.0）

```bash
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  recovery_determinism_test crash_points_test install_atomicity_test term_vote_lease_safety_test
```

`_meta/evidence/build_linux.log`（RC=0；首轮 12 步；重放后最终复验 `build_linux_final.log` 同 RC=0）：

```text
[1/12] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/raft_apply.cpp.o
[2/12] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/raft_recovery.cpp.o
[3/12] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/raft_node.cpp.o
[4/12] Linking CXX static library lib/libbustub.a
[5/12] Linking CXX executable bin/raftctl
[6/12] Linking CXX executable test/recovery_determinism_test
[7/12] Linking CXX executable test/install_atomicity_test
[8/12] Linking CXX executable test/crash_points_test
[9/12] Linking CXX executable test/term_vote_lease_safety_test
[10/12] Linking CXX executable bin/bustub-replica
[11/12] Linking CXX executable bin/replicationd
```

追加回归 target（`build_linux_extra_tests.log`，RC=0）：
`log_recovery_test` / `recovery_e2e_test` / `wal_ack_durability_test` / `durability_test` /
`compaction_test` / `crash_matrix_smoke_test`。

### 5.2 Windows（MinGW g++ 13.2.0 / Ninja / cmake 3.31.6）

```powershell
cmake --build build -j8 --target bustub_replication
```

`_meta/evidence/build_windows_bustub_replication.log`：

```text
[1/3] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/raft_apply.cpp.obj
[2/3] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/raft_recovery.cpp.obj
[3/3] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/raft_node.cpp.obj
WINDOWS_BUILD_RC=0
```

（按任务口径只编译 Windows `bustub_replication`；未跑 Windows 测试/全 target。）

---

## 6. 测试证据

### 6.1 任务要求 4 个 target（全绿）

| 测试 | 用例 | 结果 | 日志 |
|---|---|---|---|
| `recovery_determinism_test`（**要求**） | 7 tests / 1 suite | **7/7 PASS**（RC=0） | `_meta/evidence/run_recovery_determinism_test_linux.log` |
| `crash_points_test`（**要求**） | 34 tests / 1 suite | **33 PASS + 1 SKIP**（RC=0） | `_meta/evidence/run_crash_points_test_linux.log` |
| `install_atomicity_test`（**要求**） | 10 tests / 1 suite | **9 PASS + 1 SKIP**（RC=0） | `_meta/evidence/run_install_atomicity_test_linux.log` |
| `term_vote_lease_safety_test`（**要求**） | 14 tests / 1 suite | **14/14 PASS**（RC=0） | `_meta/evidence/run_term_vote_lease_safety_test_linux.log` |

**合计 65 用例：63 PASS / 2 SKIP / 0 FAIL**。2 个 SKIP 均为 `*ChildCrashWorkload` 子进程工作负载
（`GTEST_SKIP` 注释："只由 CrashHarness 以 --gtest_filter= 调度；直接跑时跳过"）——与 CI 的
`./build-linux/test/crash_points_test --gtest_brief=1` 直跑口径一致，与 S4 改动无关。
`crash_points_test` 其余 33 例全通过（含 14 处钩子注入路径，R5 风险点覆盖）。

### 6.2 追加回归（49b §3.6 验证清单中其余可用 target）

| 测试 | 用例 | 结果 |
|---|---|---|
| `log_recovery_test` | 1 | PASS |
| `recovery_e2e_test`（真进程 PITR，`BUSTUB_PITR_BIN`） | 6 | 5 PASS + 1 SKIP |
| `wal_ack_durability_test` | 12 | 11 PASS + 1 SKIP |
| `durability_test` | 6 | 6 PASS |
| `compaction_test` | 4 | 4 PASS |
| `crash_matrix_smoke_test` | 8 | 7 PASS + 1 SKIP |
| `crash_points_test --gtest_filter=*WAL*:*F*`（49b 原文口径） | 9 | **9/9 PASS** |

**追加合计 46 用例：43 PASS / 3 SKIP / 0 FAIL**（SKIP 均为 `*ChildCrashWorkload` / `ChildAckedWritesThenExit`
子进程工作负载，直跑口径跳过）；与必需 4 target 合并 **111 用例：106 PASS / 5 SKIP / 0 FAIL**。
摘要：`_meta/evidence/run_tests_summary.txt`、`_meta/evidence/run_extra_tests_summary.txt`。

---

## 7. 门禁证据

### 7.1 `verify_dir1.sh --static-only`（任务要求）

```text
[dir1] checks: PASS=6 FAIL=0
[dir1] RESULT: PASS
```

- **before（改动前）已先跑一次**：同样 `PASS=6 FAIL=0`，且 after 日志与 before **逐字节相同**
  （`cmp pre_change_verify_dir1_static.log verify_dir1_static_after.log` → IDENTICAL；重放后 final 亦相同）；
- `raft_node.h` 零 diff → S3/S4 的 61 API 检查自动保持；S4 不碰 disk 25 / wire 常量 / readyz 等检查项。

### 7.2 其他门禁

| 检查 | 命令 | 结果 |
|---|---|---|
| 改动文件格式 | `format_check.sh --files raft_node_internal.h raft_recovery.cpp raft_apply.cpp raft_node.cpp` | **PASS**（4/4 clean，clang-format 19.1.5） |
| 全量 ratchet | `format_check.sh` | rc=1，**红名单 14 个文件与 P1-S3 逐项相同**（既有 debt，无新增；`new=5→7` 为 2 个新 clean 源） |
| 分层 | `check_layers.sh` | **PASS**（core 不依赖 test harness；下层不依赖 `bustub_replica/*`） |
| 文档 lint | `python3 scripts/lint_docs.py` | **PASS**（92 文件，链接/围栏/符号引用通过） |

---

## 8. 行数 / token 账

| 文件 | 行数 | bytes | tokens |
|---|---:|---:|---:|
| `raft_node.cpp` before | 2148 | 100077 | 12418 |
| `raft_node.cpp` after | **1742** | 79329 | **9995** |
| 删除块（= 被搬内容，before 43-57 + 319-713） | 410 | — | — |
| ├ `InvokeTestHook` 模板（44-55） | 12 | — | 36 |
| ├ recovery 块（319-629） | 311 | — | 2015 |
| └ apply 块（630-712） | 83 | — | 377 |
| `raft_recovery.cpp`（新） | 355 | 17320 | 2091 |
| `raft_apply.cpp`（新） | 120 | 6013 | 430 |
| `raft_node_internal.h`（新） | 44 | 1769 | 49 |
| `CMakeLists.txt` | 109 → 113 | 5033 → 5288 | — |

**token 守恒（E7b）**：`12418（before） + 8（插入 include/using 行） = 9995（after raft） + 36（模板）
+ 2015（recovery 块） + 377（apply 块） + 3（匿名空间包裹）` ✅

**新文件 token**：`2091 + 430 + 49 = 2570 = 被搬块 2428 + 脚手架 142`；**净 token 变化**
`2570 − (12418 − 9995) = +147`（raft_node.cpp 减 2423、新文件增 2570；函数体代码总量不变，
差额全是文件头/include/namespace/using 等脚手架）。
**行数**：`2148 − 410 + 4 = 1742`；新文件合计 **519 行**；raft 侧净变化 `1742 + 519 − 2148 = +113 行`
（脚手架/文件头/namespace 开销）。

---

## 9. 与计划文本的偏差（以实测为准）

1. 49b §3.6 精确写法为「`raft_node.cpp:43-56` 的 `InvokeTestHook` 模板搬入；删匿名命名空间」，
   与实测完全一致（当前基线匿名空间 43-57；模板 + 注释 44-55）。
2. 计划未给出 recovery/apply 的行数估算；实测 recovery 355 行、apply 120 行、内部头 44 行
   （内部头比 §2.4 的 "~20 行" 估算大，因带 BusTub 文件头 + 解释性注释；模板本体仅 12 行）。
3. 计划 §2.4 称模板由 `raft_apply.cpp`/`raft_snapshot.cpp`/`raft_replication.cpp` 3 TU 使用；
   **S4 时点**实际使用方是 `raft_node.cpp`（12 处调用，含 v1 快照/AppendEntries/Propose）+
   `raft_apply.cpp`（2 处）。S6/S7 搬走后自然过渡到计划所述 3 TU 格局，本步不提前搬。
4. `raft_node.cpp` 第 295-299 行段注释横幅仍描述"持久化/commit/apply/日志 GC/v1 快照安装/启动恢复"
   —— 本步按纯移动纪律**原样保留**（不属于 S4 范围；统一清理留给 S8/S9 文档联动），
   仅在此登记为已知可读性残留。

---

## 10. 未做 / 已知限制

1. **未做 S5**：`raft_election.cpp` 不存在；`ResetElectionDeadlineLocked`/`BecomeFollowerLocked`/
   `StepDownLocked`/`BecomeCandidateLocked`/`Vote`/`StartRaft`/`RaftLoop`/`StartElection` 等定义仍在
   `raft_node.cpp`（E8 证据），S5 明确不搬的 `ResetElectionDeadline` 纯函数（含 `thread_local rng`）仍在原位。
2. **未做 S6/S7**：`raft_replication.cpp` / `raft_read.cpp` / `raft_snapshot.cpp` 不存在；
   `AppendEntries`/`Propose`/`Query`/`InstallSnapshot`/`AdvanceCommitLocked` 等仍在 `raft_node.cpp`。
3. **未做 S8/S9**：CMake 分组重排、format 全量收尾、文档/脚本锚点更新不在本步；
   `scripts/run_project_step_by_step.py` 等仍指向旧行号（S9 范围）。
4. **Windows**：按任务口径只编译 `bustub_replication`（OBJECT 目标），未构建/运行 Windows 测试。
5. **全量 CI**（`ci.sh` 19 阶段/65 target）未跑：本步验收按任务列出的 target + 追加回归 + 静态门禁执行；
   其余由 S9 全量验证覆盖。
6. 仓库内不存在 `scripts/readability/check_move_only.py`（S0–S3 均未创建），本步以 `_meta/s4_equiv.py`
   等价实现其口径（逐字节 + 逐 token + 锁 token + 定义计数 + 调用点核对），并输出逐函数 TSV，
   便于将来正式工具补建后复核。

---

## 11. 回滚

```bash
bash artifacts/rollback/P1_S4_20261202/_meta/rollback.sh          # dry-run
bash artifacts/rollback/P1_S4_20261202/_meta/rollback.sh --yes    # 还原 3 文件 + 删 3 新文件
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  recovery_determinism_test crash_points_test install_atomicity_test term_vote_lease_safety_test
```

回滚目标 = P1-S3 结束态：`raft_node.cpp` `48f83422…`、`CMakeLists.txt` `f555952f…`、
`raft_node.h` `5a0309f1…`（全程未变）。副本校验：
`cd artifacts/rollback/P1_S4_20261202 && sha256sum -c SHA256SUMS` → **3/3 OK**。

---

## 12. 证据索引（`artifacts/rollback/P1_S4_20261202/`）

| 文件 | 内容 |
|---|---|
| `MANIFEST.md` / `SHA256SUMS` / `FILELIST.tsv` / `files/` | 回滚基线（3 文件逐字节副本 + 校验） |
| `_meta/apply_s4_split.py` / `apply_s4_split.log` | 机械搬移脚本与重放输出（after 哈希 6/6 可复现） |
| `_meta/s4_equiv.py` / `_meta/evidence/s4_equiv.log` | 等价性 **60/60 PASS**（E1–E8） |
| `_meta/evidence/function_equivalence.tsv` | 10 函数逐项「逐字节/逐 token 相等」证据 |
| `_meta/moved_functions.tsv` | 10 函数 before 行号 → after 文件/行号映射 |
| `_meta/evidence/token_accounting.txt` / `state_before.txt` / `state_after.txt` | 行数/token 账、before/after 状态 |
| `_meta/evidence/build_linux.log` / `build_linux_final.log` / `build_linux_extra_tests.log` / `build_windows_bustub_replication.log` | 构建日志（RC=0） |
| `_meta/evidence/run_*_linux.log` / `*_final.log` / `run_tests_summary.txt` / `run_extra_tests_summary.txt` | 4 必需 + 7 追加测试用例（全 PASS/SKIP 明细） |
| `_meta/evidence/pre_change_verify_dir1_static.log` / `verify_dir1_static_after.log` / `verify_dir1_static_final.log` | 门禁 before/after/final（逐字节相同，PASS） |
| `_meta/evidence/format_files.log` / `format_ratchet_full.log` / `format_ratchet_compare.txt` / `check_layers.log` / `lint_docs.log` | 格式（改动文件 4/4 clean + 全量 ratchet）/分层/文档门禁 |
| `_meta/evidence/replay_after_check.log` / `env.txt` | 重放逐字节校验、环境信息 |
