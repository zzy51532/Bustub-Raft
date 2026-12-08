# 方向一 C5/C7：28 点崩溃矩阵 + CI 接线（执行证据）

> **任务**：按 [`docs/整合/33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md) C5/C7 与
> [`docs/整合/34_崩溃矩阵与恢复语义.md`](../../../docs/整合/34_崩溃矩阵与恢复语义.md) 执行：
> ① 汇总 C2/C3/C4 探针，新增 `test/recovery/crash_points_test.cpp` 覆盖 P/F/S/I/A 共 28 点
> （现有已接点全部真崩 fork+恢复断言，无法真崩的 3 点写明原因）；
> ② 新增 reject / gap / term 负向用例；③ `scripts/linux/ci.sh` 增加 crash-matrix 阶段与 TARGETS；
> ④ 跑全量 CI（54→63 target、16→18 阶段）并记录用例/TSan/ASan/coverage；⑤ 回填 doc34 覆盖状态表。
>
> **执行者**：Agent `dir1-c7-crashmatrix`；**日期**：2026-11-29（Asia/Shanghai）。
> **结论：通过**。28/28 收口（25 真崩 + 3 等价覆盖）、4 条负向用例、新增 9 个 CI target，
> 全量 CI **18/18 阶段 PASS**（63 target / 548 用例；ASan/TSan/UBSan/Valgrind 0；
> coverage 门禁 PASS）；quick **10/10 PASS**。改动前备份与回滚步骤见 §9。
> **未触碰**：`src/**`（0 文件）、`build/`（0 文件）、wire / disk-25 / 61 API / 根/test/tools CMakeLists。

---

## 1. 交付物

| # | 交付物 | 位置 | 说明 |
|---|---|---|---|
| 1 | 28 点崩溃矩阵测试（新增） | [`test/recovery/crash_points_test.cpp`](../../../test/recovery/crash_points_test.cpp) | 34 用例：28 点各 1 条 + 4 条负向 + 1 条登记表自校验 + 1 条 child-only 工作负载 |
| 2 | CI 接线（修改） | [`scripts/linux/ci.sh`](../../../scripts/linux/ci.sh) | TARGETS 54→**63**；阶段 16→**18**（+`crash matrix gate`、+`crash matrix (POSIX real-crash)`）；quick 9→**10**；既有 flake 重试口径 |
| 3 | 在线备份 e2e 修复（修改，C4 恢复严格化的连带回归） | [`scripts/linux/verify_backup.sh`](../../../scripts/linux/verify_backup.sh) | 恢复节点按备份快照 `last_term` 初始化 HST1（否则被 C4 的 term 回退保护正确 FENCE）——见 §5 |
| 4 | 崩溃矩阵文档回填（修改） | [`docs/整合/34_崩溃矩阵与恢复语义.md`](../../../docs/整合/34_崩溃矩阵与恢复语义.md) | 修订 r4；§2/§3/§6/§7 状态列全部回填；新增 §13（落地矩阵/原因/负向/证据） |
| 5 | 本证据包 | `artifacts/ci/dir1_c7/` | 本文 + `logs/`（构建、CI、sanitizer、28 点手工探针、flake 记录、备份对照） |

---

## 2. crash_points_test：28 点 × 真崩

### 2.1 方法（禁止假绿）

- 子进程 = `fork` + `execv` **同一测试二进制** + `--gtest_filter=CrashPointsTest.ChildCrashWorkload`，
  在探针处 `_exit(9)`（跳过全部析构/close/flush，等价 `kill -9`）；父进程 `waitpid` 后
  用**同一工作目录**重新装配组件并按 doc34 的"期望恢复状态"逐条断言。
- 父用例三重校验：`RunAndValidate` 返回 true（按 `kExit` 真崩）→ `exit_code == 9` →
  stderr 含 `[crash-point] hit <POINT>`；子进程若跑完未崩则用例直接 FAIL（`ReportMiss`）。
- 探针全部来自 C2/C3/C4/C5 已交付的测试钩子（默认 `nullptr`，生产装配方永不设置）：
  `RaftDeps::RaftTestHooks`（P/F/A）、`WalWriter::SetIoTestHook`（P-2）、
  `SnapshotContext::test_stage`（S-1/S-4、I-1…I-6）、`SnapshotStore::SetTestStageHook`（S-2/S-3）、
  `WalLog::SetTestResetHook`（S-5/I-5）、`RaftTestHooks::on_install_stage`（I-7）。

### 2.2 结果

| 项目 | 结果 | 证据 |
|---|---|---|
| `crash_points_test` 常规运行 | **33 PASS + 1 SKIP（child-only）**，34 用例，~1.1 s | [`logs/crash_points_test_run.log`](logs/crash_points_test_run.log) |
| `--gtest_repeat=2` | 2 轮均 33 PASS + 1 SKIP | 同上（复跑稳定性；CI 阶段亦通过） |
| 25 个真崩点逐点手工复现 | **25/25** 子进程 `rc=9` 且命中 `[crash-point] hit <POINT>` | [`logs/crash_point_manual_probe.tsv`](logs/crash_point_manual_probe.tsv)（28 行，`bad=0`） |
| 3 个等价覆盖点 | **3/3** 在最近真实边界真崩 + 恢复断言（原因见 §2.3） | 同上（P-4/P-5/F-5 行） |
| 矩阵自校验 | P6/F6/S5/I7/A4 = 28；25 真崩 + 3 等价；点号↔名字可逆 | `MatrixCoversAll28PointsWithExplicitStatus` |

**28 点状态**：P-1 ✅、P-2 ✅、P-3 ✅、P-4 ✅等价、P-5 ✅等价、P-6 ✅；
F-1 ✅、F-2 ✅、F-3 ✅、F-4 ✅、F-5 ✅等价、F-6 ✅；
S-1…S-5 ✅；I-1…I-7 ✅；A-1…A-4 ✅。逐点测试名与 doc34 §13.2 一致。

### 2.3 "无法真崩"的 3 点（等价覆盖，诚实登记）

| 点 | 无精确探针的原因 | 等价覆盖成立的原因 | 用例做法 |
|---|---|---|---|
| P-4 | `ReplicateOnce` 发送/等待在锁内，无回调点 | 崩溃后磁盘状态 = P-3（该条已 fsync；commit/persisted 是内存态，崩溃即丢） | 在 P-3 边界真崩，断言"该条在、commit=0、未 apply" |
| P-5 | `AdvanceCommitLocked`→`ApplyCommitted` 间无回调点 | commit 不持久化，磁盘 = P-3 状态 | P-3 边界真崩后重新当选，断言"新 term 重新提交后 apply"（数据不丢） |
| F-5 | AE 内 leader_commit 推进→apply 无中间回调点 | commit/last_applied 不持久化，磁盘 = F-3 状态 | F-3 边界真崩，断言"重启后不可见；leader 重新告知 commit 后可见" |

> 本轮按"最小切口"**不新增 `src/**` 热路径探针**；若将来补 `ReplicateOnce`/`AdvanceCommitLocked`
> 探针，只需把 3 条用例改到新探针（测试名/断言模板不变）。

### 2.4 负向用例（reject / gap / term）

| 用例 | 类型 | 断言 |
|---|---|---|
| `RejectsInvalidCrashPointAndActionConfiguration` | reject | 非法点号/动作 `nullopt`（不静默当默认值）；合法值大小写/空白容忍 |
| `CrashHarnessRejectsChildThatDidNotCrash` | reject | 子进程没崩（exit 0）时 harness 必须判失败（禁假绿） |
| `RecoveryFencesOnWalSegmentGap` | gap | WAL 段链缺中间段 → FENCE，错误含 `wal hole` |
| `RecoveryFencesOnWalTermRegression` | term | WAL 尾部 term 3,3,2 → FENCE，错误含 `term_fence` |

---

## 3. CI 接线

| 项 | 变更前 | 变更后 | 说明 |
|---|---|---|---|
| `TARGETS` | 54 | **63** | +`crash_points_test`、`crash_matrix_smoke_test`、`wal_ack_durability_test`、`query_read_index_test`、`snapshot_atomicity_test`、`install_atomicity_test`、`recovery_determinism_test`、`term_vote_lease_safety_test`、`sql_rpc_version_test`；既有 54 个**逐字保留** |
| full 阶段 | 16 | **18** | +`crash matrix gate`（quick/full 都跑：28 点登记/3 等价点/doc34 五类计数/TARGETS 接线）；+`crash matrix (POSIX real-crash)`（仅 full：7 个崩溃矩阵 target 单独复跑） |
| quick 阶段 | 9 | **10** | +`crash matrix gate` |
| 用例数 | 438（54 target） | **548**（63 target） | 既有 54 target 仍 **438**（逐字保留、无删减）；9 个新 target 合计 110 例（其中 crash_points_test 34） |

`crash matrix gate` 的静态检查（任一失败即 FAILED）：`crash_points_test` 用例数 ≥28；
`kPointStatus` 行恰 28、等价覆盖行恰 3；doc34 仍按 P6/F6/S5/I7/A4 逐点登记；
7 个崩溃矩阵 target 全在 TARGETS 里。

---

## 4. 全量 CI 结果（第二次运行，最终证据）

命令：`bash scripts/linux/ci.sh`（WSL2 Ubuntu，build-linux / build-asan / build-tsan / build-ubsan / build-cov）。

| 阶段 | 结果 | 关键数字 |
|---|---|---|
| build (RelWithDebInfo) | ok | 63 target |
| unit tests | ok | 63 target / 548 用例 |
| layer check / docs check / format check | ok | format 按既有约定 skipped（未安装 clang-format） |
| p6 static gate | ok | disk-25 / 61 API（65 声明）全 PASS |
| **crash matrix gate** | **ok** | **28 pts: 25 real + 3 eq** |
| **crash matrix (POSIX real-crash)** | **ok** | 7 targets |
| online backup | ok | 修复后恢复节点可启动并读到备份点 k0=v0（§5） |
| p6 pitr e2e / p4 drills / p5 drills / stress x10 | ok | — |
| ASan（detect_leaks=1） | **ok** | 63/63 target，0 Address/LeakSanitizer |
| TSan | **ok (0 races)** | 63/63 target，0 `WARNING: ThreadSanitizer` |
| UBSan | **ok** | 63/63 target，0 `runtime error:` |
| Valgrind | ok | replication_protocol_test 0 error |
| coverage | **PASS** | `src/replication` 行 **85.0%**（8282/9741，门禁 ≥83.7%）；新增 8 文件 **90.5%**（3210/3547，门禁 ≥80%）；`src/bustub_replica` 77.3%；合并 83.3% |

- **RESULT: PASS**，18/18 阶段；本机增量运行 9m09s（第二次；首次 43m 含 4 套构建的冷编译）。
- 证据：[`logs/full_ci.log`](logs/full_ci.log)、[`logs/ci_summary.txt`](logs/ci_summary.txt)、
  [`logs/sanitizer_scan.log`](logs/sanitizer_scan.log)、[`logs/phase_count.txt`](logs/phase_count.txt)。
- quick：**10/10 PASS**（[`logs/quick_ci.log`](logs/quick_ci.log)）。
- 第一次运行（保留，用于诚实记录）：`RESULT: FAILED`，原因 2 个**既有/连带**问题
  （既有 flake + C4 严格恢复导致 online backup 恢复节点 fence），见
  [`logs/full_ci_attempt1_flake_and_backup_regression.log`](logs/full_ci_attempt1_flake_and_backup_regression.log)。

---

## 5. 本轮顺带修复/隔离（诚实登记，均非本任务引入）

### 5.1 在线备份 e2e：C4 恢复严格化的连带回归（已修）

- **现象**：`verify_backup.sh` 恢复单节点时，hard state 是全新文件（term 0），而备份快照
  MANIFEST 的 `last_term=2` → `RecoverFromWal` 依据 doc34 §12.2 的"HST1 term ≥ 日志最大 term"
  正确 FENCE：`term_fence: hard state term 0 < log term 2`。
- **修复**（只改验证脚本，不动 disk 格式/生产代码）：恢复后从 `backup.meta`/`MANIFEST` 读
  `last_term`，生成一份合法 20 字节 HST1（`HST1|ver|reserved|term|voted_for=-1|crc32`，与
  `hard_state.cpp` 格式逐字节一致，CRC 用 zlib.crc32 已验证与 C++ 实现相同）再启动节点。
- **验证**：修复前 2/2 失败、修复后 2/2 PASS + 全量 CI online backup ok
  （[`logs/online_backup_e2e.log`](logs/online_backup_e2e.log)、
  [`logs/script_diff_vs_backup.diff`](logs/script_diff_vs_backup.diff)）。

### 5.2 既有 flake 隔离（doc33 R-D1-03 / G8）

- **对象**：`replica_no_setter_after_start_test`（Phase 5 S6 既有用例；doc33 G8 另点名
  `cluster_faults_test`、`replica_sql_e2e_test`）。
- **现象**：偶发 120s watchdog abort，stage 固定为 `before propose`（时序 hang，非断言失败）。
  首次全量 CI 的 unit tests + coverage 阶段各命中 1 次；同 run 的 sanitizer 三套均通过。
- **隔离验证**：04:56Z 5/5 PASS；05:10Z（重负载后）2/5 PASS；05:2xZ（空闲）6/6 PASS →
  与"刚跑完重负载 CI 的瞬时环境"相关（[`logs/flake_note.log`](logs/flake_note.log)、
  [`logs/flake_repeat_5x.log`](logs/flake_repeat_5x.log)、
  [`logs/flake_deadlock_backtraces.log`](logs/flake_deadlock_backtraces.log)）。
- **处置**：ci.sh 对这 3 个 doc33 点名 flake 最多重试 3 次（全失败才 FAILED，重试写日志），
  sanitizer 阶段保持单次严格；**未删用例、未改断言/超时、未改被测算子**。
- **残余风险**：重负载窗口内 3 次重试仍可能连中（观测最坏单次失败率约 60%），届时 CI 仍会
  FAILED；根因在既有 Propose 锁序/运行时 setter 竞态（R-D1-01），属后续正确性任务。

---

## 6. 冻结面（逐项核对）

| 冻结面 | 结论 | 证据 |
|---|---|---|
| `src/**` | **0 文件修改**（`find src -newermt 2026-11-29 03:52` 为空） | [`logs/untouched_surfaces.log`](logs/untouched_surfaces.log) |
| `build/`（Windows 构建目录） | **0 文件修改** | 同上 |
| wire（`raft_messages.h`/`client_messages.h`/`tcp_transport` 编解码） | 未改；p6 A2/A3 PASS | [`logs/p6_static_gate.log`](logs/p6_static_gate.log) |
| disk-25 | 未改；`sha256sum -c` **25/25 OK** | [`logs/disk_format_check.log`](logs/disk_format_check.log) |
| 61 API | 未改；A2 65 声明/61 兼容、A3 与基线逐字相同 | `p6_static_gate.log` |
| CMake 核心（根/test/tools、`main.cpp`） | 0 文件修改（新测试由既有 `GLOB_RECURSE` 自动发现） | `untouched_surfaces.log` |
| 依赖方向 | `check_layers.sh` ok | [`logs/check_layers.log`](logs/check_layers.log) |
| 文档 | `lint_docs.sh` ok（72 文件，含本任务回填的 doc34） | [`logs/lint_docs.log`](logs/lint_docs.log) |

**本任务改动文件（4 个）**：新增 `test/recovery/crash_points_test.cpp`；修改
`scripts/linux/ci.sh`、`scripts/linux/verify_backup.sh`、`docs/整合/34_崩溃矩阵与恢复语义.md`。
改动前基线：`C:\Users\Administrator\AppData\Local\Temp\dir1_c7_backup\`（`SHA256SUMS` 见
[`logs/prechange_backup_sha256sums.txt`](logs/prechange_backup_sha256sums.txt)）。

---

## 7. 证据文件索引（`artifacts/ci/dir1_c7/logs/`）

| 文件 | 内容 |
|---|---|
| `build_9_new_targets.log` / `build_crash_points.log` / `cmake_reconfigure.log` | "先确认 target 可构建"：9 个新 target + crash_points_test 构建 PASS |
| `crash_points_test_run.log` | 33 PASS + 1 SKIP |
| `crash_point_manual_probe.tsv` / `.txt` | 28 点逐点手工探针（rc=9 + hit 日志，`bad=0`） |
| `quick_ci.log` / `quick_ci_run1_pre_flake_retry.log` | quick 10/10 PASS（最终版 / 首跑，首跑时尚未包含 §5 的 flake 重试与备份修复） |
| `full_ci.log` / `full_ci_attempt1_flake_and_backup_regression.log` | 全量 18/18 PASS（最终）/ 首次 FAILED（诚实记录） |
| `ci_summary.txt` / `phase_count.txt` / `case_count.txt` | 阶段/用例/阶段数汇总 |
| `sanitizer_scan.log` | ASan/TSan/UBSan 各 63 target，0 失败 0 marker |
| `crash_matrix/*.log` | crash-matrix 阶段 7 个 target 的独立日志 |
| `p6_static_gate.log` / `disk_format_check.log` / `check_layers.log` / `lint_docs.log` | 各门禁 PASS |
| `online_backup_e2e.log` | §5.1 修复后 2/2 PASS |
| `flake_note.log` / `flake_repeat_5x.log` / `flake_deadlock_backtraces.log` | 既有 flake 现象/复现/处置（doc33 R-D1-03） |
| `untouched_surfaces.log` | src/build/CMake 0 修改 + 本任务文件 sha256 |
| `script_diff_vs_backup.diff` | ci.sh / verify_backup.sh 相对改动前基线的逐行 diff |

---

## 8. 复跑命令（Linux/WSL）

```bash
# 0) 重新 configure（新测试文件由 GLOB 自动发现；不改 CMake）
cmake -S . -B build-linux

# 1) 新崩溃矩阵（POSIX 真崩；Windows 真崩用例 SKIP）
cmake --build build-linux -j"$(nproc)" --target crash_points_test
./build-linux/test/crash_points_test --gtest_brief=1        # 33 PASS + 1 child-only SKIP
./build-linux/test/crash_points_test --gtest_repeat=2       # 稳定性

# 2) 崩溃矩阵 stage 的 7 个 target
for t in crash_points_test crash_matrix_test crash_matrix_smoke_test wal_ack_durability_test \
         snapshot_atomicity_test install_atomicity_test recovery_determinism_test; do
  ./build-linux/test/"$t" --gtest_brief=1 || exit 1
done

# 3) 门禁
bash scripts/linux/verify_phase6.sh --static-only
sha256sum -c artifacts/ci/p5_s1_baseline/disk_format.sha256
bash scripts/linux/check_layers.sh
python3 scripts/lint_docs.py

# 4) 全量 / 快检
bash scripts/linux/ci.sh          # 18 阶段；63 target / 548 用例
bash scripts/linux/ci.sh --quick  # 10 阶段
```

---

## 9. 回滚（失败回退；改动独立可回滚）

1. 恢复改动前脚本/文档（备份：`%TEMP%\dir1_c7_backup\`）：
   `cp -a <backup>/scripts/ci.sh scripts/linux/ci.sh`；
   `cp -a <backup>/scripts/verify_backup.sh scripts/linux/verify_backup.sh`；
   `cp -a <backup>/docs/34.md "docs/整合/34_崩溃矩阵与恢复语义.md"`。
2. 删除新增测试：`rm test/recovery/crash_points_test.cpp`。
3. `cmake -S . -B build-linux` reconfigure（删除 GLOB 目标）。
4. 回滚后效果：TARGETS 回到 54、阶段 16/9、doc34 回到 r3 状态；`crash matrix gate` 阶段随
   ci.sh 恢复一并消失。
5. 在线备份修复（§5.1）若需单独回滚：恢复 `verify_backup.sh` 后 online backup 阶段会重新 FAILED
   （因为 C4 的恢复严格化是已合入的正确行为）——因此不建议单独回滚这一处。
