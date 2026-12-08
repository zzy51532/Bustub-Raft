# T02-Windows 执行报告（Windows 全量构建 + 39 测试）

> 任务来源：`docs/整合/18_Phase4终审.md` §12-N1（T02-Windows，P0）、§11.2-1、§11.3-1。
> 执行人：t02-windows（子代理）；执行时间：2026-11-27 09:50–10:12（Asia/Shanghai）。
> 角色边界：**只构建/测试，不改 `src/`、`test/`、`scripts/`、`CMakeLists.txt` 的源码内容**；
> 写范围仅 `artifacts/ci/20261127_baseline/windows_t02/**`（新目录）与对 `artifacts/ci/20261127_baseline/windows_summary.md` 的追加。
> 构建/测试期间 `build/` 只被正常的 cmake/ninja 命令写入（任务卡要求），无手工改 build 配置。

---

## 0. 结论摘要（先看）

| 项 | 结果 |
|---|---|
| Windows `build/` 重配 | ✅ `cmake -S . -B build`，exit 0（CMake 3.31.6-msvc6 / Ninja 1.12.1 / MinGW g++ 13.2.0 / **RelWithDebInfo**） |
| 全量构建（default `all`） | ✅ **30/30 步，0 error，0 warning**（09:51:19–09:51:49）；产出 13 个 bin，含 3 个工具 |
| 39 个 recovery/replica test target | ✅ **76/76 步，0 error，0 warning**（09:52:05–09:52:47）；39/39 exe 生成 |
| 全部 test target（`build-tests`） | ✅ **65/65 步，0 error**；82 个 test exe；`ctest --show-only` = 394 tests（另有 8 条**既有**无关警告，见 §2.3） |
| 39 测试执行（5 轮全量） | ⚠️ 每轮 **177 例**（Linux 210）；**4 例 POSIX 运行时 skip**；基线二进制上 **2 个确定性红**（B9 + 新发现）+ **1 个 Windows-only flake**。**B9 已在基线之后由 T17 修复并隔离验证（Windows 5/5、Linux 6/6，见 §4.3 后续）** |
| 与 Linux 基线差异 | Windows 少 33 例（POSIX 编译期裁掉）、多 4 例运行时 skip、多 5–7 例失败（其中 4 例 B9 已知；B9 修复后再重构建应降为 1 例新红） |
| T02-Windows 判定 | **条件性 PASS（不能判"全绿"）**：构建门禁 PASS；B9 与 POSIX 例外已登记（B9 后续已修复），**剩余 2 项例外需 lead 决策**：`sql_state_machine_test` 新确定性红 + `snapshot_state_test` flake（见 §6） |
| 源码冻结状态 | 构建与 run1/run2 均在 00:47 冻结基线（632/632 SHA 一致，09:52:56 复核）；**09:57:41 起 T04 修改源码**，09:59:59 起 T17 也落盘；`build/` 现在已落后于工作区源码（见 §5） |

---

## 1. 环境与基线

| 项 | 值 |
|---|---|
| 平台 | Windows 本机（Git Bash/MSYS 文件层），`C:\Users\Administrator\Desktop\bustub-master` |
| 构建目录 | `build/`（已有目录，重新 configure + 增量全 target 构建；**未做 from-scratch clean build**，见 §7 证据缺口） |
| Generator / CMake | Ninja 1.12.1 / CMake 3.31.6-msvc6（VS2022 内置） |
| 编译器 | MinGW-w64 g++ 13.2.0（`C:\mingw\mingw-w64-gcc-13.2-stable-r40\bin\g++.exe`，与 CMakeCache 一致） |
| 构建类型 | `CMAKE_BUILD_TYPE=RelWithDebInfo`（`configure.log`: `-- Build type: RelWithDebInfo`） |
| CXX flags | `-Wno-error=format -DBACKWARD_SYSTEM_UNKNOWN -Drandom=rand`（CMakeCache 原值，未改动） |
| 源码基线 | 2026-11-27 00:48 工作区；`sync/sha_win.txt` **632/632 OK**（09:50 预检、09:52:56 构建后复检均全 OK） |
| Linux 基线（对比用） | T02 证据包：WSL2 Ubuntu / g++ 15.2.0 / 16 vCPU，38 target × 209 用例/阶段 + `log_recovery_test` 手工 1 例，全 PASS（`artifacts/ci/20261127_baseline/runs/run5/tmp_logs/ci_base_*.log`） |

---

## 2. 构建结果（0 error）

### 2.1 重配

```text
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo   # exit 0, configuring 1.8s + generating 1.4s
```
日志：`logs/configure.log`。

### 2.2 默认全量 `cmake --build build -j8`

```text
[1/30] ... [30/30] Linking CXX executable bin\bustub-htable-bench.exe
BUILD_ALL_EXIT=0        # 30 步，0 warning，0 error，30 秒
```
`build/bin/` 13 个可执行文件全部重链接，含任务卡要求的 3 个工具：

| 工具 | 路径 | 大小 | mtime |
|---|---|---|---|
| `bustub-replica` | `build/bin/bustub-replica.exe` | 183,584,414 B | 09:51 |
| `bustub-sql-client` | `build/bin/bustub-sql-client.exe` | 8,664,909 B | 09:51 |
| `raftctl` | `build/bin/raftctl.exe` | 8,360,219 B | 09:51 |

`raftctl.exe` 实跑冒烟：输出 `usage: raftctl --port <P> ...`（可执行，非空壳）。

### 2.3 39 个测试 target + 全部 test target

```text
cmake --build build -j8 --target <39 recovery/replica targets>
[1/76] ... [76/76] Linking CXX executable test\sql_state_machine_test.exe
BUILD_TESTS_EXIT=0      # 76 步，0 warning，0 error

cmake --build build -j8 --target build-tests     # 全部 test target
[1/65] ... [65/65]  (ctest --show-only 输出 Total Tests: 394)
BUILD_TESTS_ALL_EXIT=0  # 65 步，0 error；82 个 test exe
```
- 39 个目标构建日志：`logs/build_39tests.log` —— **0 warning / 0 error**。
- 全部 test target 日志：`logs/build_all_test_targets.log` —— **0 error**；8 条 warning 全部是**既有**的、与本任务 39 个测试无关的存储层测试代码（`test/storage/b_plus_tree_delete_test.cpp:110`、`b_plus_tree_insert_test.cpp:86/106`、`b_plus_tree_tombstone_test.cpp:37/175/192/239/301`，`-Wshift-count-overflow`），不属 4 个 replication 模块改动范围。

### 2.4 构建输出时间戳（用于证明后续源码漂移未污染二进制）

```
build/lib/libbustub.a                                09:51:42
.../bustub_replication.dir/tcp_transport.cpp.obj     09:51:39
.../bustub_replication.dir/snapshot_service.cpp.obj  09:51:23
39 个 build/test/<target>.exe                        09:52:19–09:52:37（全部）
build/.ninja_log 最终                                 09:58:39
```
> 09:57 之后 T04/T17 的源码改动**没有**触发 `build/` 重新编译（`build-tests` 日志中无 `tcp_transport/snapshot_service` 编译行，lib/exe mtime 未变），因此 run1–run5 全部跑在 **00:47 冻结基线构建出的二进制**上。

---

## 3. 39 测试执行结果

### 3.1 方法

- 从仓库根目录执行 `./build/test/<target>.exe --gtest_brief=1`（与 `scripts/linux/ci.sh` 的 Linux 口径一致），单进程串行；超时 240 s（无任何用例触发超时）。
- 重复 5 轮全量（run1–run5），另加针对性重复（`logs/run_repeat_driver.log`、`logs/snapshot_state_iso20.log`、`logs/snapshot_iso*`）。
- run2–run5 额外输出 gtest XML（`tests_run2..5/*.xml`），XML 中 `<testcase>` 合计 **177** 条/轮，与日志计数一致。

### 3.2 5 轮全量结果（每轮都是 39 个 exe / 177 例）

| 轮次 | exe | 用例 ran | passed | failed | skipped | 非零退出 target | 与"仅确定性红"相比 |
|---|---|---|---|---|---|---|---|
| run1（09:53） | 39 | 177 | **168** | 5 | 4 | 2（chunked、sql_state） | ✅ 干净（只有 B9 + sql_state） |
| run2（09:55） | 39 | 177 | **167** | 6 | 4 | 3（+snapshot_state 1 例） | ⚠️ 多 1 flake |
| run3（09:58） | 39 | 177 | **166** | 7 | 4 | 3（+snapshot_state 2 例） | ⚠️ 多 2 flake |
| run4（10:00） | 39 | 177 | **167** | 6 | 4 | 3（+snapshot_state 1 例） | ⚠️ 多 1 flake |
| run5（10:01） | 39 | 177 | **168** | 5 | 4 | 2（chunked、sql_state） | ✅ 干净（只有 B9 + sql_state） |

**规范口径（取 run5 干净轮，XML=`tests_run5/`）**：
- **39/39 target 构建成功并执行**；其中 **32/39 有 ≥1 用例**，**7 个 target 在 Windows 上 0 用例**（整文件 POSIX-only 编译剔除，exit code 0 但无测试，见 §4）。
- **ran 177 / passed 168 / failed 5 / skipped 4**。
- 失败 5 例 = 已知 B9 4 例（`chunked_snapshot_test`）+ 新发现确定性红 1 例（`sql_state_machine_test`）。
- 另：run2–run4 的 `snapshot_state_test` 间歇红 4/50 例（见 §5-F-W3），**不是**每轮必现。
- 逐 target 对账表：`table_per_target.md`（39 行，含 Linux 用例数、Windows ran/pass/red/skip、compile-out）。

### 3.3 与 Linux 基线逐项差异

| 维度 | Linux（T02 证据包） | Windows（本报告） | 差异说明 |
|---|---|---|---|
| 测试文件 / target | 39 文件，38 进 CI + 1 手工 | 39 target 全部构建执行 | 一致 |
| 用例数 | **210**（209 × 38 target + log_recovery 1） | **177**（176 + log_recovery 1） | **-33**：POSIX 编译期剔除（7 个整文件 target = 17 例；`chunked_snapshot 1`、`durability 2`、`metrics 2`、`partition 2`、`replication_protocol 10→1 stub` 净 -9） |
| 运行时 skip | 0 | **4**（`ReplicationConcurrencyTest.StatusQueryNotBlockedBySlowFollower`、`ReplicationProtocolTest.PosixOnly`、`SymmetricRaftTest.ThreeNodesElectReplicateAndFailover`、`WalCrashTest.KillNineLeavesRecoverablePrefix`） | Windows 上显式 `GTEST_SKIP`（fork/kill/POSIX socket 语义） |
| 失败 | 0（209/209 PASS，5 存档轮 ×4 构建） | **5（run5 干净轮）**：4 = B9 已知，1 = 新发现 | 4 个 B9 为 doc14 已登记；新增 1 个见 §4.2 |
| 全量通过率 | 100% | run5: 168/177 = **94.9%**；剔除 B9 例外 4 例后 172/177 = 97.2% | — |
| 平台工具链 | g++ 15.2.0 / WSL2；有 TSan/ASan/UBSan/Valgrind/coverage | MinGW g++ 13.2.0；无 TSan/ASan/UBSan/Valgrind/coverage（MinGW 不支持） | 工具链差异，非本任务可消除 |
| 构建 | 4 构建（RelWithDebInfo/ASan/TSan/UBSan） | 仅 RelWithDebInfo（本任务卡口径） | — |

### 3.4 POSIX-only 登记（skip 清单）

**A. 运行时 skip（4 例，可执行但显式跳过）**

| target | 用例 | 原因（源码位置） |
|---|---|---|
| replication_concurrency_test | `ReplicationConcurrencyTest.StatusQueryNotBlockedBySlowFollower` | `test/recovery/replication_concurrency_test.cpp:72-74` `GTEST_SKIP() << "POSIX-only test"` |
| replication_protocol_test | `ReplicationProtocolTest.PosixOnly` | `test/recovery/replication_protocol_test.cpp:490`（`#else` 分支的占位用例，原始 socket 用例仅在 POSIX 编译） |
| symmetric_raft_test | `SymmetricRaftTest.ThreeNodesElectReplicateAndFailover` | `test/recovery/symmetric_raft_test.cpp:74-76` `GTEST_SKIP() << "对称 Raft 目前只在 Linux 上验证…"` |
| wal_file_test | `WalCrashTest.KillNineLeavesRecoverablePrefix` | `test/recovery/wal_file_test.cpp:175-177` `GTEST_SKIP() << "fork/kill 只在 POSIX 上可用"` |

**B. 编译期整文件剔除（7 个 target，Windows 上 0 用例；Linux 共 17 例）**

| target | Linux 用例数 | 守卫位置 |
|---|---|---|
| multi_node_test | 6 | `test/recovery/multi_node_test.cpp:32-380` `#if !defined(_WIN32)` |
| crash_matrix_test | 4 | `test/recovery/crash_matrix_test.cpp:53-157`（`TEST` 全部在 `#if !defined(_WIN32)` 内） |
| append_batch_test | 2 | `test/recovery/append_batch_test.cpp:164-...`（两个 TEST 均在守卫内） |
| prevote_test | 2 | `test/recovery/prevote_test.cpp:38-284` |
| auth_test | 1 | `test/recovery/auth_test.cpp:44` |
| cluster_faults_test | 1 | `test/recovery/cluster_faults_test.cpp:62-201` |
| fault_rpc_test | 1 | `test/recovery/fault_rpc_test.cpp:56` |

**C. 编译期部分剔除（5 个 target，共少 16 例、多 1 个 stub）**

| target | Linux→Windows | 被剔除用例（源码守卫） |
|---|---|---|
| chunked_snapshot_test | 6→5 | `ChunkedSnapshotClusterTest.LeaderSendsSnapshotToLaggingFollower`（`chunked_snapshot_test.cpp:306-421`） |
| durability_test | 6→4 | `AckSurvivesKillNine`（:261）、`VoteSurvivesKillNine`（:303），守卫 `:259-346` |
| metrics_test | 3→1 | `HttpEndpointsAndCounters`（:136）、`RpcScopeCountsFailuresPerType`（:237） |
| partition_test | 3→1 | `CrashedFollowerCatchesUpFromWal`（:70）、`RepeatedCrashesKeepCommittedPrefix`（:127） |
| replication_protocol_test | 10→1(stub) | 10 个真实 socket 用例在 `#if !defined(_WIN32)`（:254-446），Windows 只剩 `PosixOnly` stub（运行时再 skip） |

> 合计：Linux 210 − Windows 177 = **33 例编译期剔除**（17 + 16 − 1 stub 口径，逐 target 见 `table_per_target.md`）。

---

## 4. 构建错误与失败项（全部登记，无"假绿"）

### 4.1 构建错误 / 警告

- **构建错误：0**（default all、39 tests、build-tests 三个命令全部 exit 0）。
- **警告：0**（default all + 39 tests）；build-tests 的 8 条警告均为**既有**无关测试代码（§2.3），与本任务 4 个 replication 模块无关。

### 4.2 新增确定性红：`sql_state_machine_test.FileSnapshotStreamsDatabase`（**doc18 未登记，需处理**）

- 现象：**5/5 轮全量 + 3/3 单独重复均稳定 1/17 红**，`rc=1`，耗时 18–31 ms。
- 报错：
  ```text
  unknown file: Failure
  C++ exception with description "filesystem error: cannot remove: 另一个程序正在使用此文件，进程无法访问。
   [C:\Users\ADMINI~1\AppData\Local\Temp\bustub_sql_file_snapshot_test\snapshot.bin.database.tmp]"
  thrown in the test body.
  [  FAILED  ] SqlStateMachineTest.FileSnapshotStreamsDatabase
  ```
- 根因（静态定位）：`src/bustub_replica/sql_state_machine.cpp:679-742` 的 `SqlCommandStateMachine::SerializeToFile`：
  - `:683` 左右打开 `std::ifstream database_input(temp_database, ...)`;
  - `:740` 在 `database_input` **仍打开**的情况下调用 `std::filesystem::remove(temp_database)`；
  - POSIX 允许删除已打开文件（Linux 全绿）；Windows 的 `DeleteFile` 对未共享删除的打开句柄返回共享冲突，`std::filesystem::remove` 抛 `filesystem_error`，用例失败。
  - 同一模式还出现在该函数的失败分支 `:690/:697/:734`（正常路径以 `:740` 为主）。
- 归类：**Windows-only 确定性产品缺陷**（不是测试脚本问题；异常从产品函数抛出）。**不属于 B9**（B9 的根因文件是 `src/replication/snapshot_store.cpp` 的 `SaveFromFile`）。
- 建议：在 T04/T05/T16 或新任务中修复（`remove` 前 `database_input.close()`，或改用 `std::error_code` 版本并在失败时带错误码返回）。本次任务为只构建/测试，未改源码。

### 4.3 已知红（B9 复核）：`chunked_snapshot_test` 4/5 红

- 现象：**5/5 轮全量 + 3/3 重复均稳定 4 红/5**（失败：`InstallsInChunksAndResetsLog`、`OutOfOrderChunkGetsResumeOffset`、`ReinstallWhenAlreadyCaughtUpIsIdempotent`、`ContinuesAppendingAfterInstallAndSurvivesRestart`；通过：`CorruptChunkIsRejectedWithoutSideEffects`）。
- 断言失败形态：`SendChunks(...)` 返回 false（`chunked_snapshot_test.cpp:164/205/247/269`）。
- 根因与 doc14 **B9** 完全吻合，且修复前代码仍在：
  - `src/replication/snapshot_store.cpp:330-331`：`std::FILE *state_file = std::fopen(state_out.c_str(), "rb")` + `file::SyncFile(state_file)`；
  - `src/replication/file_util.cpp:26-31`：Windows 分支 `_commit(_fileno(file))`，对只读句柄返回 `EBADF` → `SaveFromFile` 返回 false（调用链 `snapshot_service.cpp:395` → `snapshot_store.cpp:244` → `:330`），Linux 的 `fsync` 对只读 fd 合法。
- 与 doc18 §5.3 的登记一致（"4/5 红"），本次复核确认（在 00:47 基线二进制上）**仍存在**。
- **后续（T17 已完成，非本任务结果）**：T17 于 09:59:59 落盘 B9 修复（仅 `src/replication/snapshot_store.cpp`，Windows 分支 `fopen(...,"r+b")`，Linux 保持 `"rb"`；当前文件 SHA `43ee27c0…`，`file_util.cpp` 未改仍 `7f64fd55…`），并在**隔离源树/独立构建/独立 TMP** 下完成 A/B/C 对照：
  - Windows：A（补丁）`chunked_snapshot_test` **5/5 PASSED**；B（换回原文件）**1 passed / 4 failed**（失败名与本节 before 基线完全一致）；C（恢复补丁）**5/5 PASSED**；
  - Linux/WSL：`chunked_snapshot_test` **6/6 PASSED**（含 POSIX-only 集群用例）；
  - 证据包：`artifacts/ci/b9/`（`summary.md`、`b9.patch`、before/after gtest 日志、SHA256、环境记录）。
  - 因此：**B9 状态 = 已修复（修复后验证在隔离环境完成）；本报告 §4.3 的 4/5 红是"修复前 before 基线"**。共享 `build/` 仍是基线二进制，需在 T04/T17 停手后重新构建才能在本目录复核 5/5。

### 4.4 Windows-only flake：`snapshot_state_test`（**doc18 未登记，需决策**）

- 现象：**不是确定性红**，5 轮全量中 3 轮出现 0–2 例失败（共 4/50 例次 ≈ 8%），单进程隔离重复亦偶发：
  - 失败用例漂移：`SnapshotStoreTest.SaveAndLoadRoundTrip`、`SnapshotStoreTest.KeepsOnlyLatestGenerations`、`SnapshotStoreTest.V1SnapshotCanBeMigratedToV2Generation`、`SnapshotServerTest.ReplaysWalTailAfterSnapshotOnRecovery`、`SnapshotServerTest.AppliesCommittedEntriesAndSnapshotsThenRecovers`；
  - 错误形态 1：`cannot publish snapshot generation`（`snapshot_store.cpp:143/361` 的 `Save` 发布路径：`remove_all(final_path)` + `std::filesystem::rename(tmp_path, final_path)` 间歇返回错误）；
  - 错误形态 2：`filesystem error: cannot remove all: ... 另一个程序正在使用此文件`（固定 `%TEMP%` 目录被并发进程占用）；
  - 失败后残留 `%TEMP%/bustub_snapshot_state_test/<case>/snap-*.tmp` 目录（证明 rename 发布失败），证据：`logs/temp_leftovers_run3.txt`。
- 已做的排除/归因实验：
  1. **跨进程共用固定 %TEMP% 必现冲突**：同时启动两个 `snapshot_state_test.exe`（共享默认 `%TEMP%`）→ 两个进程都红，报错形态完全一致（`repeat/conc_A.log`、`repeat/conc_B.log`）；
  2. T17 确认其在 ~10:01–10:03 从私有构建用**默认 %TEMP%** 跑过同一 exe，与我的 run3/重复实验重叠（跨进程冲突成立）；
  3. 但改用**每进程唯一 TEMP**、且对方静默后再跑，仍偶发红（unique-TEMP 20 次 7 红，另有一次 15 次 2 红；`--gtest_filter` 单用例 30 次 2 红）→ 说明还存在**非跨进程**的 Windows 文件语义/外部扫描瞬时锁问题（rename 发布路径没有重试/错误码日志）。
- 归类：**Windows-only 环境/文件语义 flake（非确定性）**，不能计入"产品确定性红"，但**也不能算绿**；建议由 T17（Windows B9 文件语义）或 T04/T05 在 `SnapshotStore::Save` 发布路径加重试 + 保留 `error_code` 日志，并让测试使用每进程唯一 TMP 后复跑确认。
- 统计口径：全量 5 轮 = 4/50 例次失败；隔离重复（含 unique-TEMP/非 TEMP 目录）合计约 14/105 例次失败（波动大，12:00–10:12 期间系统有 T04/T17 并发构建/测试，详见 §5）。

---

## 5. 源码冻结状态与并发干扰（重要）

本轮**没有修改任何源码/脚本**；但工作区在任务期间被其他并行子任务修改：

| 时间 | 事件 | 证据 |
|---|---|---|
| 09:50:22 | T02-Windows 开始；`sha256sum -c sync/sha_win.txt` = **632/632 OK** | `logs/sha_precheck.txt` |
| 09:51:19–09:58:39 | 全部构建（default all → 39 tests → build-tests）+ 39 测试 run1/run2 完成 | `logs/build_*.log`、`tests*/` |
| 09:52:56 | 构建后复检：**632/632 OK**（源码仍冻结） | `logs/sha_after_build.txt` |
| **09:57:41** | **T04 开始改源码**：`snapshot_service.h` | `logs/source_state_evidence.txt` |
| 09:58:30–09:58:51 | T04 改 `snapshot_service.cpp`、`tcp_transport.h`、`tcp_transport.cpp` | 同上 |
| 09:59:35–09:59:59 | T04/T17 又改 `test/recovery/fault_injection_test.cpp`、`chunked_snapshot_test.cpp`、`src/replication/snapshot_store.cpp` | 同上 |
| 10:00:45 | 最终 SHA 复核：**7 个文件 FAILED**（均为上述外部改动） | 同上 |

关键隔离证据：
- 39 个 test exe 的 mtime 为 **09:52:19–09:52:37**，`libbustub.a` 为 **09:51:42**，`build/.ninja_log` 最后写入 **09:58:39**；09:59 之后 `build/` 无任何文件变化（`find build -newermt '2026-11-27 09:59:00'` 为空）。
- `build-tests` 构建日志中没有 `tcp_transport/snapshot_service` 的重新编译行 → **run1–run5 全部使用 00:47 冻结基线编译出的二进制**，结果口径为"基线 Windows 结果"，不受 T04/T17 源码漂移影响。
- 但 **`build/` 现在已落后于工作区**：T04/T17 的新源码需要重新构建后才能作为后续验收（属于 T04/T17/T07 的门禁，不是 T02-Windows 的构建错误）。
- T17 的过程性证据（邮件/协作消息）也确认其 B9 补丁只计划改 `snapshot_store.cpp`；本轮 B9 red 的 before 基线已交付（见 §4.3）。

---

## 6. 对照 doc18 §11.3-1（G0/Windows 判据）的验收结论

doc18 §11.3-1 原文要求："Windows `cmake --build build -j8` 0 error；39 个可运行 test 全绿或登记 B9/POSIX 例外；`build/.ninja_log` 晚于 00:47 源码；`windows_summary.md` 更新。"

| 判据 | 结果 | 说明 |
|---|---|---|
| `cmake --build build -j8` 0 error | ✅ PASS | default all + 39 tests + build-tests 全部 0 error（§2） |
| `build/.ninja_log` 晚于 00:47 源码 | ✅ PASS | 09:58:39 > 00:48（§2.4） |
| 3 个工具构建 | ✅ PASS | `bustub-replica` / `bustub-sql-client` / `raftctl`（§2.2） |
| 39 个可运行 test 全绿或登记 B9/POSIX 例外 | ⚠️ **部分满足（B9 已修复，剩余 2 项）** | B9（chunked 4/5，已在基线之后由 T17 修复并隔离验证 5/5，见 §4.3 后续）与 POSIX-only（4 运行时 skip + 33 编译剔除 + 7 零用例 target）**均已登记**；但 **仍有 2 项不在原 B9/POSIX 例外内**：① `sql_state_machine_test` 1/17 确定性红（新 Windows 产品缺陷，§4.2）；② `snapshot_state_test` Windows-only flake（§4.4） |
| `windows_summary.md` 更新 | ✅（本报告同时追加） | 见 `artifacts/ci/20261127_baseline/windows_summary.md` 新增节 |

**判定**：
- **构建门禁 = PASS**（0 error、全 target、工具齐全、ninja_log 前移）。
- **测试门禁 = 条件性 PASS / 不能判"Windows 全绿"**。
  - B9 与 POSIX 两项例外已满足（B9 由 T17 修复并在隔离环境 5/5 验证；共享 `build/` 需重建后复核）。
  - 若 lead 接受 "B9 + POSIX 例外" 口径，并**新增登记**（或先修）`sql_state_machine_test` 确定性红与 `snapshot_state_test` flake，则 T02-Windows 可闭合 G0。
  - 若严格按"39 全绿或仅 B9/POSIX 例外"，则**尚未达标**（1 个新确定性红、1 个 flake）。
- **建议 lead 决策项**：
  1. 是否把 `sql_state_machine_test.FileSnapshotStreamsDatabase` 作为 Windows 已知红登记（并映射修复任务：`sql_state_machine.cpp:740` close-before-remove）；
  2. 是否把 `snapshot_state_test` 的 Windows flake 登记为环境例外（并映射 T17/T04 加 rename 重试 + error_code 日志；测试改每进程唯一 TMP）；
  3. T04/T17 完成后必须**重新构建 `build/` 并重跑本 39 测试**（当前 build/ 已落后于源码）。

---

## 7. 证据缺口 / 限制（不隐瞒）

1. **未做 from-scratch clean build**：任务卡方式是 `cmake -S . -B build` + `cmake --build build`，本轮在已有 build/ 上做的是"重配 + 全 target 增量构建"（全 target 均成功，0 error）；未验证"删除 build/ 后从零全量编译"的耗时与稳定性（全量 clean build 需要 ~10–20+ 分钟，且会破坏 T17/T04 共用的 build/，故未做）。
2. **Windows 无 sanitizer 覆盖**：MinGW 无 TSan/ASan/UBSan/Valgrind；本报告只有 RelWithDebInfo 结果。Linux 侧 TSan/ASan 结论仍以 T02 证据包为准。
3. **snapshot_state_test flake 根因未 100% 定位**：已证明跨进程共用固定 %TEMP% 必现冲突，且唯一 TEMP 下仍有残余偶发；精确 Win32 错误码未打印（代码只返回通用错误字符串），需要后续加日志/重试后复测。flak 计数受期间 T04/T17 并发构建/测试影响，波动较大（0–35%）。
4. **run1 无 XML**：run1 只保留日志（`tests/*.log`）；XML 证据以 run2–run5 为准（`tests_run2..5/*.xml`）。
5. 测试运行时间与环境：5 轮全量均为单进程串行；Windows 测试总时长每轮约 40–45 s（不含构建）。

---

## 8. 证据路径（均在 `artifacts/ci/20261127_baseline/windows_t02/`）

| 证据 | 路径 |
|---|---|
| 重配日志 | `logs/configure.log` |
| 默认全量构建日志 | `logs/build_all.log` |
| 39 test target 构建日志 | `logs/build_39tests.log` |
| 全部 test target 构建日志 | `logs/build_all_test_targets.log` |
| 源码 SHA 预检 / 构建后 / 漂移证据 | `logs/sha_precheck.txt`、`logs/sha_after_build.txt`、`logs/source_state_evidence.txt` |
| run1 日志 | `tests/<target>.log`、`tests/summary.tsv` |
| run2–run5 日志 + XML + 汇总 | `tests_run2..5/<target>.log`、`*.xml`、`summary*.tsv` |
| 逐 target 对账表 | `table_per_target.md` |
| 失败项/重复实验 | `tests_run2..5/*.log`、`repeat/`、`logs/run_repeat_driver.log`、`logs/snapshot_state_iso20.log` |
| 临时目录残留（flake 证据） | `logs/temp_leftovers_run3.txt` |
| 测试驱动脚本（只读源码，仅供复现） | `run_tests*.sh` |
| 本报告 | `windows_t02_report.md` |
| T17 B9 修复证据（后续，非本任务产出） | `artifacts/ci/b9/`（`summary.md`、`b9.patch`、A/B/C 与 Linux 日志、SHA256） |

复现命令（Windows Git Bash，仓库根目录）：

```bash
CM="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
"$CM" -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
"$CM" --build build -j8
"$CM" --build build -j8 --target log_replication_test tcp_robustness_test ... log_recovery_test   # 39 targets
bash artifacts/ci/20261127_baseline/windows_t02/run_tests.sh    # 39 exe × --gtest_brief=1
```
