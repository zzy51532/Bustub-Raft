# 方向一 C3/C4 实施证据：读索引回填 + 快照/安装原子性

> 任务来源：[`docs/整合/33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md) C3（W3 读一致性）
> 与 [`docs/整合/34_崩溃矩阵与恢复语义.md`](../../../docs/整合/34_崩溃矩阵与恢复语义.md) §4/§5（S 类 5 点 + I 类 7 点）。
> 执行者：Agent `dir1-c3-snapshot`；日期：2026-11-29（Asia/Shanghai）。
> **结论：通过**。G11 修复（红→绿）、S/I 全 12 点真崩探针与恢复断言、安装失败 fence、
> 快照发布原子性与"保存失败不回收"硬化全部落地；6 个要求 target 与 43 个回归 target 全绿；
> `verify_phase6.sh --static-only` PASS（disk 25 重基线 4 文件、61 API 未变），`check_layers.sh` / `lint_docs.py` PASS。
> **未触碰** `build/`、wire 字节格式、61 API、根/`test`/`tools` CMakeLists 核心。

## 1. 任务 → 实现 → 证据映射

| # | 任务要求 | 实现 | 测试/证据 |
|---|---|---|---|
| 1 | 修 G11：`RaftNode::Query` 成功路径回填 `QueryReply.read_index`（字段已存在、不改 wire）；follower 两步读用该值；新增 `test/replica/query_read_index_test.cpp` | `src/replication/raft_node.cpp` `Query` 尾部 `reply.read_index = read_index;`（失败路径保持 -1）；`raft_node.h` 契约注释；未改 `client_messages.h`/`tcp_transport.cpp` 编解码 | **修复前必红**：`logs/g11_red.log`（`read_index=-1`，1 例 FAILED）；**修复后绿**：`logs/g11_green.log`（4/4 PASS）；`QueryReadIndexTest.QueryReplyExposesReadIndex` / `LeaderReadIndexRequestCarriesReadIndex` / `FollowerTwoStepReadWaitsForLeaderReadIndex` / `FollowerReadWithoutMinApplyIndexIsStale` / `QueryFailureKeepsReadIndexUnset` |
| 2 | 快照生成原子性：`SnapshotStore::Save/SaveFromFile` 发布顺序 `temp→fsync→MANIFEST→fsync dir→rename→清理旧代`；保存失败不 `CompactTo`/`CompactWal` | `snapshot_store.cpp`：统一发布序列 + `PublishLocked`（同 index 先 rename 成 `snap-N.retired-*` 再发布，失败回滚；不再"先删旧代再 rename"）；失败路径 `DiscardPath` 清理 tmp；`CleanupBroken` 扩展（`snap-*.tmp`/`snap-*.retired-*`/缺 MANIFEST/`take-*.bin`/`incoming-*.part`）；`Scan()` 只认 `snap-<数字>/MANIFEST` 完整目录；`snapshot_service.cpp` 仅 `saved_new && result>0` 时回收 | `SnapshotAtomicityTest.PublishOrderIsStateManifestThenRename`（事件序列逐项断言）、`SaveFailureDoesNotCompactOrLoseLatestGeneration`、`SaveFromFileFailureLeavesOldGenerationOnly`、`ReplaceSameIndexGenerationKeepsOneValidGeneration`、`HalfWrittenFormsAreIgnoredAndCleaned` |
| 3 | `InstallChunk` 失败语义：restore 后 WAL reset 失败必须 fence/不可继续服务；install_base 只在成功后；S-1…S-5、I-1…I-7 至少 S-2/S-4/I-3/I-5 接 crash_point 探针 | `raft_node.h/.cpp`：`install_fenced_` + `InstallFenced()/InstallFenceReason()/FenceInstall()`；`Propose/Query/AppendEntries/InstallSnapshot/ApplyCommitted` 全部拒绝；v1 `InstallSnapshot` WAL reset 失败同样 fence；`ReplicaServer::HandleSql` 拒绝（不改公有 API）；`SnapshotService::SnapshotContext::is_fenced` 拒绝生成/发送/安装快照；`RecoverFromWal` 新增 "WAL 物理位置 ≤ 快照 base → rebase；不收敛拒绝启动"；**S/I 全 12 点**接探针（`SnapshotStoreTestStage`/`SnapshotTestStage`/`WalLogTestStage`/`RaftTestHooks::on_install_stage`，全部默认 nullptr） | `InstallAtomicityTest.InstallBaseFailureFencesNodeUntilRestart`（fence 四路径 + 重启恢复）、`InstallSuccessPublishesThenAdvancesBase`、`InstallPublishFailureRollsBackWithoutFence`；12 个真崩父用例（S-1…S-5/I-1…I-7）；`logs/crash_probes_manual.log`：12/12 点 `exit=9` 且命中 `[crash-point] hit <POINT>` |
| 4 | 新增 `test/recovery/snapshot_atomicity_test.cpp`、`test/recovery/install_atomicity_test.cpp` | 新增 2 文件（11 例 / 10 例；含 fork+`_exit(9)` 真崩父用例与子进程工作负载；Windows 真崩用例自动 SKIP） | `snapshot_atomicity_test`：10 PASS + 1 SKIP（child-only）；`install_atomicity_test`：9 PASS + 1 SKIP |
| 5 | 不改 wire/disk 字节格式/61 API/CMake 核心；先备份；构建指定 target；失败回退；不碰 `build/` | 备份 13 文件到 `%TEMP%\dir1_c3_backup\`（含 `SHA256SUMS`）；wire/CMake 全未改；disk-25 中 4 文件按 doc31 §6.2 惯例重基线（不改字节格式，证据见 `frozen_header_diffs.md`）；只在 `build-linux/` 构建（`build/` 0 文件被写） | `logs/static_gate_phase6.log`（C1/A2/A3/S2 PASS）、`logs/disk_format_check.log`（25/25 OK）、`logs/backup_manifest.log`、`build/` mtime 检查 |

## 2. 源码改动（8 文件）

| 文件 | 改动 |
|---|---|
| `src/replication/raft_node.cpp` | ① `Query` 成功路径回填 `read_index`（G11）；② install fence：`FenceInstall/InstallFenced/InstallFenceReason` + `Propose/Query/AppendEntries/InstallSnapshot/ApplyCommitted` 拒绝；③ v1 `InstallSnapshot` 的 I-7 探针（`on_install_stage`）+ WAL reset 失败 fence；④ `InstallBase` WAL reset 失败 fence；⑤ `RecoverFromWal` 的 WAL rebase/拒绝规则（I-4/I-5 恢复语义） |
| `src/include/replication/raft_node.h` | ① `RaftTestHooks::on_install_stage`（I-7，默认 nullptr）；② `InstallFenced()/InstallFenceReason()` 公开内部查询；③ `install_fenced_`/`install_fence_reason_`/`FenceInstall`；④ Query 的 G11 契约注释 |
| `src/replication/snapshot_store.cpp` | ① 发布序列统一：state.bin → MANIFEST → fsync(tmp) → rename → fsync(父目录) → 清理旧代；② `PublishLocked`：同 index 换代 retired 过渡、失败回滚、成功后删 retired；③ 失败路径清理 tmp；④ `Scan` 只认完整代（必须有 MANIFEST）；⑤ `CleanupBroken` 半截形态矩阵（tmp/retired/缺 MANIFEST/take/incoming）；⑥ S-2/S-3 探针 |
| `src/include/replication/snapshot_store.h` | `SnapshotStoreTestStage` 枚举 + `SetTestStageHook`（S-2/S-3，默认 nullptr）+ `PublishLocked/DiscardPath/NotifyTestStage` 私有声明 |
| `src/replication/snapshot_service.cpp` | ① S-1/S-4、I-1…I-6 探针调用点；② install_base 失败事件 `install_fail{stage=install_base}` 与"不得继续服务"契约注释；③ fence 期间拒绝 `TakeSnapshot`/`LoadForSend`/`InstallChunk` |
| `src/include/replication/snapshot_service.h` | `SnapshotTestStage` 枚举 + `SnapshotContext::test_stage`（默认 nullptr）+ `SnapshotContext::is_fenced`（装配方注入） |
| `src/replication/wal_log.cpp` | I-5/S-5 探针：`Reset()` 两处（旧段删光/新段已建）、`TruncateBefore()` 旧段已删后；`NotifyTestReset` |
| `src/include/replication/wal_log.h` | `WalLogTestStage` 枚举 + `SetTestResetHook`（默认 nullptr）+ `NotifyTestReset` |
| `src/replication/tcp_transport.cpp` | `ReplicaServer::HandleSql` 在安装失败 fence 后拒绝 SQL（方法体收口，公有签名不变）；构造期把 `context.is_fenced` 接到 `RaftNode::InstallFenced` |
| `test/replica/query_read_index_test.cpp` | **新增**：G11 红→绿 + 两步 follower 读链路（4 例） |
| `test/recovery/snapshot_atomicity_test.cpp` | **新增**：S-1…S-5 真崩 + 发布顺序/失败不回收/换代/半截矩阵（11 例，1 child-only） |
| `test/recovery/install_atomicity_test.cpp` | **新增**：I-1…I-7 真崩 + I-5 fence + 重装幂等 + 发布失败回滚（10 例，1 child-only） |

> 新增测试文件由 `test/CMakeLists.txt` 既有 `GLOB_RECURSE` 自动发现；**未改任何 CMake 文件**（`cmake -S . -B build-linux` reconfigure 即可）。

## 3. 测试结果（本机 Linux/WSL，RelWithDebInfo）

| 项目 | 命令 | 结果 |
|---|---|---|
| 要求 target 1/6 | `./build-linux/test/query_read_index_test --gtest_brief=1` | **4/4 PASSED** |
| 要求 target 2/6 | `./build-linux/test/snapshot_atomicity_test --gtest_brief=1` | **10 PASSED + 1 SKIP（child-only）** |
| 要求 target 3/6 | `./build-linux/test/install_atomicity_test --gtest_brief=1` | **9 PASSED + 1 SKIP（child-only）** |
| 要求 target 4/6 | `./build-linux/test/chunked_snapshot_test --gtest_brief=1` | **9/9 PASSED** |
| 要求 target 5/6 | `./build-linux/test/snapshot_state_test --gtest_brief=1` | **10/10 PASSED** |
| 要求 target 6/6 | `./build-linux/test/crash_matrix_smoke_test --gtest_brief=1` | **7 PASSED + 1 SKIP（child-only）** |
| 回归矩阵 43 target | `bash artifacts/ci/dir1_c3/run_c3_tests.sh --regression` | **43/43 ok，RESULT: PASS**（`logs/regression_matrix.log`、`logs/reg_*.log`、`logs/repro_full_pass.log`；含 `multi_node/linearizability/durability/fault_injection/wal_log/snapshot/replica_*` 等） |
| 端到端复跑脚本 | `bash artifacts/ci/dir1_c3/run_c3_tests.sh --regression` | **RESULT: PASS**（6 要求 target + 43 回归 + 静态门禁 + disk 25 全过；`logs/repro_full_pass.log`） |
| 真崩探针覆盖 | `logs/crash_probes_manual.log` | **12/12** S-1…S-5、I-1…I-7：子进程 `exit=9` + `[crash-point] hit <POINT>` |
| G11 红→绿 | `logs/g11_red.log` / `logs/g11_green.log` | 移除回填时 `read_index=-1` FAILED；恢复后 4/4 PASSED（恢复文件 sha256 与修复版一致，见 `logs/g11_red_green_summary.log`） |
| 静态门禁 | `bash scripts/linux/verify_phase6.sh --static-only` | **PASS**（C1 disk25 / A2+A3 61 API / S2 / S4 / S5） |
| 分层门禁 | `bash scripts/linux/check_layers.sh` | ok |
| 文档 lint | `python3 scripts/lint_docs.py` | ok（72 files） |

### 3.1 真崩用例的"不是假绿"判据

- 子进程一律 `fork` + `execv` 重新执行同一测试二进制，由 `BUSTUB_CRASH_POINT` 指定点；命中即
  `[crash-point] hit <POINT> action=exit` + `_Exit(9)`（跳过析构/flush = kill -9 等价）。
- 父进程 `waitpid` 校验 **退出码 9**；若子进程没崩（正常跑完）测试会在子进程里 FAIL（`ReportMiss`），
  harness 判 `RunAndValidate=false`，父用例 FAIL。**不存在"没崩却算通过"**。
- 每个父用例在**同一工作目录**重建组件并断言 doc34 §4/§5 的"期望恢复状态"（不是只断言"没崩"）。

## 4. 冻结面与重基线（诚实登记）

| 冻结面 | 结论 | 证据 |
|---|---|---|
| **wire**（`raft_messages.h` / `client_messages.h` / `tcp_transport.*` 编解码） | **未改**；G11 使用既有 `QueryReply.read_index` 字段 | `verify_phase6.sh` A2/A3 PASS；`source_diff_vs_backup.log` 中 `tcp_transport.cpp` 仅 `HandleSql` 方法体 + 构造期接线（无编解码/帧格式 diff） |
| **61 API / 65 公有声明** | **未增删改**（本任务没有新增 `ReplicaServer` 公有声明） | A2 `decls=65/61`、A3 `65 vs 65` PASS |
| **disk 25（字节布局）** | **格式不变**；4 文件按 doc31 §6.2 惯例重基线：`snapshot_store.h/.cpp`（发布顺序/清理/探针）、`wal_log.h/.cpp`（默认 nullptr 探针） | 见 `frozen_header_diffs.md` + `disk_format.sha256.before_c3` + `logs/disk_format_check.log`（25/25 OK） |
| **CMake 核心** | **未改**（根/test/tools `CMakeLists.txt`、`main.cpp`）；新测试由 GLOB 自动发现 | 本次改动文件清单见 §2；无 CMake 文件 |
| **`build/`** | **未触碰**（0 个文件在会话开始后修改；构建全部在 `build-linux/`） | `find build -newermt` 0 |
| **第三方/依赖方向** | 未改 `third_party/`；`replication` 未反向 include `bustub_replica` | `check_layers.sh` ok |

## 5. 复跑命令

```bash
# 1) 准备（Linux/WSL）
cmake -S . -B build-linux
ninja -C build-linux query_read_index_test snapshot_atomicity_test install_atomicity_test \
      chunked_snapshot_test snapshot_state_test crash_matrix_smoke_test

# 2) 要求 target
for t in query_read_index_test snapshot_atomicity_test install_atomicity_test \
         chunked_snapshot_test snapshot_state_test crash_matrix_smoke_test; do
  ./build-linux/test/$t --gtest_brief=1
done

# 3) 回归矩阵（43 target，见 logs/regression_matrix.log 的列表）
bash artifacts/ci/dir1_c3/run_c3_tests.sh --regression

# 4) 门禁
bash scripts/linux/verify_phase6.sh --static-only
bash scripts/linux/check_layers.sh
python3 scripts/lint_docs.py
sha256sum -c artifacts/ci/p5_s1_baseline/disk_format.sha256
```

## 6. 残余风险 / 本轮未做（诚实登记）

1. **`/readyz` 统一未做**：安装失败 fence 后，`ReplicaServer::HandleSql` / Raft 写读路径都会拒绝，
   但 `ReplicaApp`/`replicationd` 的 `/readyz` 语义统一（G3）按 doc33 属 **C7**；本轮只在内部
   `RaftNode::InstallFenced()` 暴露状态，未改 61 API、未改 `replica_builder.cpp` 的 readyz。
2. **Windows 真崩用例 0 执行**：`fork`+`_exit` 仅 POSIX；按 doc33 §5.3 由 `CrashHarness::Supported()`
   自动 `GTEST_SKIP`（本轮只跑了 Linux/WSL）。软失败/fence/原子性非崩溃断言跨平台可跑。
3. **P/F/A 类崩溃点仍归 C5**：本轮只交付 S/I 全 12 点；P-1、F-1 等仍无真崩（doc34 §7 已更新统计）。
4. **sanitizer / 覆盖率**：本轮未跑 ASan/TSan/UBSan/Valgrind 与 coverage gate（属 C8 全量验收口径）；
   新增测试在 RelWithDebInfo 下全绿，建议 C8 统一跑。
5. **`Query` 在读点等待超时**：失败路径保持 `read_index=-1`（fail-fast），不对超时返回旧读点；
   与 doc32 §5.2/R6 一致。
6. **v1 全量安装的 I-7 stage 探针**只覆盖"内存 log 已 reset、SnapshotFile/WAL 未落盘"窗口；
   v1 成功路径的既有用例仍由 `snapshot_test` 覆盖。
7. **flake 登记**：`replica_no_setter_after_start_test` 在第一次 43-target 连跑中出现 1 次
   `watchdog timeout: 运行期 setter + App 停机 (stage=before propose)`（120s 后 abort）；
   随后单独复跑 **30/30 PASS**、`run_c3_tests.sh --regression` 完整重跑 **PASS**。该用例是既有
   用例（依赖运行期 setter 与 RaftLoop/apply 的时序），失败 stage 落在 `Propose` 等待，
   **未触发本轮新增的 install fence / 快照发布 / RecoverFromWal rebase 路径**；按 doc33 R-D1-03
   口径登记为既有时序 flake（不删除、不弱化断言；失败时重复 ≥3 次再判）。证据：`logs/flake_note.log`。

## 7. 回滚

- 备份目录：`%TEMP%\dir1_c3_backup\files\`（13 文件） + `%TEMP%\dir1_c3_backup\SHA256SUMS`；
  清单见 `logs/backup_manifest.log`。
- 回滚 = 用备份覆盖 13 文件 + 删除本轮新增的 3 个测试文件 + 恢复
  `artifacts/ci/p5_s1_baseline/disk_format.sha256`（用 `disk_format.sha256.before_c3`）+ reconfigure。
- 新增文件清单（回滚时必须删除）：
  `test/replica/query_read_index_test.cpp`、`test/recovery/snapshot_atomicity_test.cpp`、
  `test/recovery/install_atomicity_test.cpp`、`artifacts/ci/dir1_c3/**`（证据可选保留）。
