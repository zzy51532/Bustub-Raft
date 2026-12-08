# 方向一 C8 验证汇总（dir1_c8）

> **任务**：按 [`docs/整合/33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md) C8 的"只做验证"口径，
> 复跑全量/快速 CI、Windows 重建与测试、静态门禁与 flake/文档检查，汇总数字与残余风险。
> **执行者**：子代理 `dir1-c8-verify`；**日期**：2026-11-29 05:23–05:47（Asia/Shanghai）。
> **边界**：**未改源码 / 未改 CMake / 未删 `build/`**；本目录以外只写 `artifacts/**`。
> **结论**：**Linux/WSL 全绿（18/18 阶段、63/63 target、548 例 0 失败）；Windows 构建全绿，功能用例 433/495 通过，
> 4 个 target 共 5 例确定性失败，均为 Windows 平台语义差异（其中 1 例暴露 `WalLog::Reset` 删除失败被静默忽略的跨平台缺口）。**

---

## 1. 结论速览

| # | 验证项 | 结果 | 证据 |
|---|---|---|---|
| 1 | WSL `bash scripts/linux/ci.sh`（全量） | **PASS：18/18 阶段**、**63 target**、**548 例**（543 PASS + 5 SKIP + 0 FAIL）、退出码 0；耗时 **9m49s** | [`linux_full_ci.log`](linux_full_ci.log) |
| 2 | WSL `bash scripts/linux/ci.sh --quick` | **PASS：10/10 阶段**；耗时 **59s** | [`linux_quick_ci.log`](linux_quick_ci.log) |
| 3 | ASan（63 target，`detect_leaks=1`） | **0 报错**；补充复跑 63/63 rc=0、0 个 marker | [`asan_logs/`](asan_logs/) · [`sanitizer_evidence.txt`](sanitizer_evidence.txt) |
| 4 | TSan（63 target） | **0 data race**；补充复跑 62/63 rc=0、0 个 `WARNING: ThreadSanitizer`；1 例功能 flake（见 §7.2） | [`tsan_logs/`](tsan_logs/) · [`tsan_flake_rerun.log`](tsan_flake_rerun.log) |
| 5 | UBSan（63 target） | **0 报错**；补充复跑 63/63 rc=0、0 个 `runtime error:` | [`ubsan_logs/`](ubsan_logs/) |
| 6 | Valgrind memcheck（`replication_protocol_test`） | **0 errors / 0 leaks**（definitely/indirectly/possibly lost 全 0） | [`valgrind_logs/`](valgrind_logs/) |
| 7 | coverage（`src/replication` + 新增 8 文件） | **85.1%（8292/9741）≥83.7**；新增 8 文件 **90.5%（3210/3547）≥80**；`src/bustub_replica` 77.3%（2214/2866）、合并 83.3%（10506/12607）；**门禁 PASS** | [`linux_full_ci.log`](linux_full_ci.log) |
| 8 | Windows 重新 configure `build/` + 构建 63 target | **305/305 步 exit 0，0 error**（5 条既有课程代码 warning）；`build.ninja` 已含 9 个新增 target | [`windows_configure.log`](windows_configure.log) · [`windows_build63.log`](windows_build63.log) |
| 9 | Windows 跑 63 target（真崩用例 SKIP） | 59/63 target rc=0；**495 例：433 PASS / 5 FAIL / 57 SKIP**；8 个 target 在 Windows 上 0 用例（整文件 POSIX-only 编译掉） | [`win_tests/run1/`](win_tests/run1/) |
| 10 | `verify_phase6.sh --static-only` | **PASS**（S1/C1/A2/A3/S2/S4/S5 全 PASS：20 文件、disk 25、65 声明/61 兼容 API、S3 契约、CI 接线） | [`p6_static.log`](p6_static.log) |
| 11 | `verify_phase5.sh --no-static` | **PASS**（3 节点 SQL e2e：create/insert/select、kill follower 续写、重启追平、healthz 3/3、SIGTERM 优雅停机） | [`p5_dynamic.log`](p5_dynamic.log) |
| 12 | `crash_points_test --gtest_repeat=2` | **PASS**：2 轮 ×（33 PASS + 1 SKIP），exit 0，耗时 1.8 s / 2.9 s | [`crash_points_repeat2.log`](crash_points_repeat2.log) |
| 13 | `python3 scripts/lint_docs.py` | **PASS**：**73 个文件**（全量 CI 时 72 个；并行 docs 任务随后新增 `35_…完成报告.md`） | [`lint_docs.log`](lint_docs.log) |
| 14 | 源码/CMake 漂移 | `src/`、`test/`、`tools/` 在 05:22 之后 **0 文件修改**；`build/`（7.7 G）与 `build-linux/`（6.6 G）原样保留 | §11 |

> **一句话**：Linux/WSL 侧 C8 的 DoD 数字（18 阶段 / 63 target / 548 例 / 4 sanitizer 0 / coverage 门禁）全部达成；
> Windows 侧暴露 5 例平台差异（既有代码 + 测试基础设施），未修复（本次只验证），详见 §6/§8。

---

## 2. 全量 CI（`scripts/linux/ci.sh`，18/18 PASS）

- 运行：WSL2 Ubuntu（`Linux 6.18.40.1-microsoft-standard-WSL2`，16 vCPU），仓库路径 `/mnt/c/.../bustub-master`。
- 起止：`2026-11-29 05:23:40 +08:00` → `05:33:29 +08:00`（**9m49s**；构建目录为 C7 遗留的 warm build，全量重建未发生在本次）。
- 退出码：0；CI summary 末行 `RESULT: PASS`；**无任何 `FAILED`/`FLAKY-RETRY` 行**。

| # | 阶段 | 结果 | 备注 |
|---|---|---|---|
| 1 | build (RelWithDebInfo) | ok | `build-linux`，63 target |
| 2 | unit tests | ok | 63 target 全绿（逐 target 见 [`linux_base_counts.tsv`](linux_base_counts.tsv)/[`linux_unit_logs/`](linux_unit_logs/)） |
| 3 | layer check | ok | core 不依赖 test harness / bustub_replica |
| 4 | docs check | ok | 72 文件（当时 doc35 尚未生成） |
| 5 | format check | ok | `clang-format 未安装` → skipped（环境既定，非失败） |
| 6 | p6 static gate | ok | 见 §5.1 |
| 7 | crash matrix gate | ok | 28 点 = 25 真崩 + 3 等价；doc34 P6/F6/S5/I7/A4 齐 |
| 8 | crash matrix (POSIX real-crash) | ok | 7 个崩溃矩阵 target 单独复跑 |
| 9 | online backup | ok | `verify_backup.sh` |
| 10 | p6 pitr e2e | ok | `bustub-pitr-test` + `pitr_test.py` |
| 11 | p4 deployment drills | ok | `verify_p4.sh` |
| 12 | p5 fault injection + soak | ok | `verify_p5.sh`（soak 20 s） |
| 13 | stress (repeat + shuffle) | ok | tcp_robustness / replication_protocol ×10 |
| 14 | asan | ok | 63 target，0 报错 |
| 15 | tsan | ok (0 races) | 63 target |
| 16 | ubsan | ok | 63 target |
| 17 | valgrind | ok | `replication_protocol_test` |
| 18 | coverage | PASS | 数字见 §1 #7；`coverage gate PASS` |

### 2.1 Linux 用例统计（63 target / 548 例）

| 指标 | 数值 |
|---|---|
| target 数 | **63**（既有 54 逐字保留 + C5/C7 新增 9） |
| 注册用例 | **548**（既有 54 target = 438；新增 9 target = 110） |
| 执行结果 | **543 PASS / 5 SKIP / 0 FAIL** |
| SKIP 分布 | `crash_points_test`、`crash_matrix_smoke_test`、`install_atomicity_test`、`snapshot_atomicity_test`、`wal_ack_durability_test` 各 1 例（child-only 辅助用例，仅由 crash harness 子进程调度） |

> 逐 target 数字见 [`linux_base_counts.tsv`](linux_base_counts.tsv)（取自同一批二进制在 quick 阶段逐 target 的 gtest 日志，
> 与全量阶段 unit tests 阶段 ok 对应；全量阶段 ci.sh 仅记录阶段级结果）。

### 2.2 覆盖率（与 C7/C0 对照）

| 口径 | C8（本次） | C7（`artifacts/ci/dir1_c7`） | 门禁/基线 |
|---|---|---|---|
| `src/replication` 行 | **85.1%（8292/9741）** | 85.0%（8282/9741） | ≥83.7% → PASS |
| 新增 8 文件行 | **90.5%（3210/3547）** | 90.5%（3210/3547） | ≥80% → PASS |
| `src/bustub_replica` 行 | 77.3%（2214/2866） | 77.3%（2214/2866） | 只报告 |
| 合并行 | 83.3%（10506/12607） | 83.3%（10496/12607） | 只报告 |
| C0 基线（doc31） | 84.9% | — | 本次 ≥ 基线 |

> 与 C7 相比 `src/replication` **+10 行**（85.0→85.1），同 63 target/同口径，差异来自个别分支的时序性执行，未下降。

---

## 3. 快速 CI（`ci.sh --quick`，10/10 PASS）

- 起止 `05:33:56 → 05:34:55`，耗时 **59 s**；`RESULT: PASS`。
- 阶段：build、unit tests、layer check、docs check、format check、p6 static gate、crash matrix gate、online backup、p6 pitr e2e、stress x10。
- 证据：[`linux_quick_ci.log`](linux_quick_ci.log)。

---

## 4. Windows（MinGW）重新 configure + 构建 + 测试

**环境**：Windows `10.0.26200.9457`（16 vCPU）、MinGW g++ 13.2.0、CMake 3.31.6-msvc6、Ninja；构建目录 `build/`（**未删除，仅重新 configure**）。

### 4.1 reconfigure（会重新生成 build.ninja，纳入 9 个新增 target）

- 命令：`cmake -S . -B build -G Ninja`（沿用原 cache 的 MinGW 工具链 / RelWithDebInfo）。
- 结果：`Configuring done (2.7s) / Generating done (3.2s)`，exit 0；`build.ninja` 由 `2026-11-28 15:48` 更新为 `2026-11-29 05:24:46`，其中 `crash_points_test` 相关条目出现 25 处（此前 0）。
- 证据：[`windows_configure.log`](windows_configure.log)。

### 4.2 构建 63 target

- 命令：`cmake --build build -j 8 --target <targets63.txt 的 63 个 target>`。
- 结果：**305/305 步，exit 0，0 error**，耗时 `05:35:28 → 05:39:29`（4m01s）。5 条 warning 均来自既有课程代码
  （`comparison_expression.h` `-Wreturn-type`、`generic_key.h` `-Wstringop-overflow`），与复制层无关。
- 证据：[`windows_build63.log`](windows_build63.log)、63 个 exe 的 sha256 见 [`win_tests/run1/exe_sha256.txt`](win_tests/run1/exe_sha256.txt)。

### 4.3 测试结果（63 target；真崩用例 SKIP）

- 运行：63 个 target 全部执行（其中 8 个因整文件 POSIX-only 编译掉而 0 用例，其余 55 个有实际用例），每进程独立 `TEMP/TMP`，timeout 300 s；起止 `05:39:34 → 05:41:56`（2m22s），无残留进程。
- **63 target → 59 个 rc=0，4 个 rc=1**；用例合计 **495**（= Linux 548 − 54 个 POSIX-only 编译掉 + 1 个 Windows-only stub，逐 target 恒等式已校验 0 不一致）。
  - **433 PASS / 5 FAIL / 57 SKIP**；
  - 57 个 SKIP = 真崩用例（POSIX fork/exec harness，`crash_points_test` 30、`crash_matrix_smoke_test` 5、`install_atomicity_test` 7、`snapshot_atomicity_test` 6、`wal_ack_durability_test` 2）+ 其他 POSIX-only 运行时跳过（`s4_lifecycle` 2、`object_store` 符号链接 1、`replication_concurrency`/`replication_protocol`/`symmetric_raft`/`wal_file` 各 1）。
  - **8 个 target 在 Windows 上 0 用例**（整文件 POSIX-only 编译掉）：`auth_test`、`multi_node_test`、`crash_matrix_test`、`append_batch_test`、`prevote_test`、`fault_rpc_test`、`cluster_faults_test`、`sql_rpc_version_test`。
- 证据：[`win_tests/run1/console.log`](win_tests/run1/console.log)、[`win_tests/run1/summary.tsv`](win_tests/run1/summary.tsv)、[`win_tests/run1/skips_detail.txt`](win_tests/run1/skips_detail.txt)、[`win_tests/run1/failures_detail.txt`](win_tests/run1/failures_detail.txt)。

### 4.4 5 例失败：隔离复跑确认**确定性失败**（非 flake）

| # | target / 用例 | 现象 | 根因分类 |
|---|---|---|---|
| 1 | `wal_timeline_test` / `WalTimelineTest.PathForWalDir` | 期望 `wal/wal_timeline.jsonl`，实际 `wal\wal_timeline.jsonl` | **测试级**：断言硬编码 POSIX `/` 分隔符（产品用 `std::filesystem`）；Windows 必然失败 |
| 2 | `object_store_test` / `ObjectStoreTest.LocalStoreRejectsUnusableRoot` | root 为普通文件时 `Get/Exists/Delete` 返回 not-found（期望 IO 错误） | **平台 IO 语义**：Windows 对"文件下的路径"stat/create 的错误码分类与 POSIX `ENOTDIR` 不同 |
| 3 | `object_store_test` / `ObjectStoreTest.ParseRejectsUnsafeUriShapes` | `MakeObjectStore("file:///C:/Users/x")` 在 Windows 返回非空（期望 nullptr） | **测试级**：该断言注释即写明"在 POSIX 上必须拒绝"，但缺 `#if !defined(_WIN32)` guard |
| 4 | `crash_matrix_smoke_test` / `CrashMatrixSmokeTest.FaultyFsInjectsFiniteFailures` | `FaultyFs.Fsync(renamed)` 第二次返回 false | **测试基础设施**：`test/support/faulty_fs.h` Windows 分支用 `_sopen_s(_O_RDONLY)+_commit`；`_commit` 对只读句柄失败（POSIX fsync 只读 fd 合法） |
| 5 | `install_atomicity_test` / `InstallAtomicityTest.InstallBaseFailureFencesNodeUntilRestart` | 第二次重启 `Build` 失败：`wal hole: segment wal-000000004.log starts at 4, expected 2 (previous segment wal-000000001.log ends at 1)` | **产品代码平台缺口（跨平台健壮性）**：`WalLog::Reset` 用 `std::filesystem::remove(..., ignored)` **静默忽略删除失败**；Windows 旧段（被占用）删不掉 → 残留 `wal-000000001.log`，后续重启误判 WAL 空洞。失败现场已取到残留文件：`…/install_fence/wal/{wal-000000001.log, wal-000000004.log}` |

- 隔离复跑（独立 `TEMP`）5 例 **全部复现**，同一现象、同一断言失败 → 确定性平台差异，不是随机 flake。
- 证据：[`win_tests/rerun/`](win_tests/rerun/)；根因代码位置：`src/replication/wal_log.cpp`（`WalLog::Reset`）、`test/support/faulty_fs.h`、`test/replica/wal_timeline_test.cpp:138`、`test/replica/object_store_test.cpp:910/1169`。

### 4.5 POSIX-only 平台差异盘点（静态扫描，只读）

- 工具：[`scan_posix_only_c8.py`](scan_posix_only_c8.py) → [`posix_only_inventory.tsv`](posix_only_inventory.tsv)。
- 结果：**54 个用例**在 `#if !defined(_WIN32)` 分支内（Windows 编译掉），分布在 **18 个 target**；另有 **1 个 Windows-only stub**（`replication_protocol_test.ReplicationProtocolTest.PosixOnly`）。
- 分布（例）：`sql_rpc_version_test` 10、`replication_protocol_test` 10、`multi_node_test` 8、`object_store_test` 4、`crash_matrix_test` 4、`append_batch_test` 2、`durability_test` 2、`metrics_test` 2、`partition_test` 2、`prevote_test` 2，其余 8 个 target 各 1。
- 与 C5 前 t18 的 34 例/12 target 相比增加，属 C5/C7 新增 target 引入的 POSIX-only 用例（崩溃真崩、权限注入、raw socket 等）。

---

## 5. 第 4 步验证（静态门禁 / P5 e2e / 崩溃 repeat / docs lint）

### 5.1 `verify_phase6.sh --static-only`（PASS）

```
[p6] PASS  S1 Phase 6 文件存在（20 个）
[p6] PASS  C1 disk 25 不变（25 个 WAL/Snapshot/HardState/SqlCommand/SQP5 文件 sha256）[files=25]
[p6] PASS  A2 ReplicaServer 公有声明 = 65 条（兼容 API = 61）[decls=65, compat=61]
[p6] PASS  A3 公有声明逐字等于 public_api_61.txt 基线 [65 vs 65]
[p6] PASS  S2 disk 25 + 61 API 不变量
[p6] PASS  S4 S3 可选适配静态契约（默认 OFF / 明确 unsupported / 无 SDK 依赖）
[p6] PASS  S5 CI 接线（4 个新测试 + p6 静态门禁 + PITR e2e）
[p6] static gate PASS
P6_STATIC_EXIT=0
```

### 5.2 `verify_phase5.sh --no-static`（PASS）

3 节点真实进程 SQL e2e 全流程通过：3/3 `/readyz`、选主、CREATE/INSERT 42/SELECT 42、kill follower 后续写 43/读 43、原目录重启
`/readyz 200` 且 `last_applied=4 >= max_commit=4` 自动追平、重启后 44/44、`/healthz` 3/3、SIGTERM 退出 rc=143（预期）。
证据：[`p5_dynamic.log`](p5_dynamic.log)（`P5_DYNAMIC_EXIT=0`）。

### 5.3 `crash_points_test --gtest_repeat=2`（PASS）

两轮各 `34 tests`：**33 PASS + 1 SKIP**（child-only），`CRASH_REPEAT2_EXIT=0`；证据：[`crash_points_repeat2.log`](crash_points_repeat2.log)。

### 5.4 `python3 scripts/lint_docs.py`（PASS）

`[docs-lint] ok：73 个文件，链接/围栏/符号引用通过`（`LINT_DOCS_EXIT=0`）。
注：全量 CI 时是 72 个文件；并行 docs 任务在 05:38 前后新增 `docs/整合/35_方向一正确性硬化完成报告.md`，故本次独立 lint 为 73。
证据：[`lint_docs.log`](lint_docs.log)。

---

## 6. 失败 / 平台差异 / 异常

### 6.1 本次验证自身没有引入失败

- Linux/WSL：0 失败；全量 CI 无 flake 重试记录。
- Windows：5 例失败（§4.4 表）——全部为**既有代码/测试**在 Windows 上的平台差异，**不是 C8 验证操作的产物**（本任务 0 源码改动，见 §11；此前的 Windows 测试证据 t18 仅覆盖 39 个 recovery/replica target，且早于 P6/P7 新增测试，本树无这些 target 的 Windows 运行记录）。

### 6.2 补充证据中的 1 例 TSan flake（已隔离 3/3 PASS）

- 为把 sanitizer 结果持久化（WSL `/tmp` 是 tmpfs，ci.sh 的 per-target 日志在 VM 空闲停机后丢失），在**全量 CI 之外**复跑了 ASan/TSan/UBSan 63 target：
  - ASan：63/63 rc=0、0 marker；UBSan：63/63 rc=0、0 marker；Valgrind：rc=0、`ERROR SUMMARY: 0 errors`。
  - TSan：62/63 rc=0、**0 个 `WARNING: ThreadSanitizer`**；唯一 rc≠0 为 `chunked_snapshot_test`
    （`LeaderSendsSnapshotToLaggingFollower`：`SnapshotIndex()>=40` 实际 0，属**功能时序断言**，非 data race），
    且该复跑与 Windows 63 target 测试**并发**运行（CPU 争用）。
- 隔离复跑 3 轮：**3/3 全 PASS（9/9 用例）** → 判定为负载相关 flake，按 doc33 R-D1-03 口径登记，**不改变全量 CI TSan 阶段 PASS 的权威结论**。
- 证据：[`sanitizer_evidence.txt`](sanitizer_evidence.txt)、[`tsan_flake_rerun.log`](tsan_flake_rerun.log)、[`tsan_logs/chunked_snapshot_test.log`](tsan_logs/chunked_snapshot_test.log)。

---

## 7. 残余风险

| # | 风险 | 等级 | 说明 / 建议 |
|---|---|---|---|
| 1 | **Windows 5 例确定性失败**（§4.4） | Medium | 本任务只验证，未修复。其中 #5 是产品代码 `WalLog::Reset` 忽略删除错误，属跨平台健壮性缺口（Windows 上可导致恢复误判 WAL 空洞）；#1/#2/#3/#4 为测试断言/测试基础设施/错误码分类差异。建议后续单独任务修复（`src/replication/wal_log.cpp` + 3 处 test）。 |
| 2 | Windows 未跑 sanitizer / PITR e2e / Valgrind | Low | doc33 §5.3 既定：Windows 只验证 base；TSan/PITR 不具备。 |
| 3 | `WalLog::Reset` 删除失败静默忽略 | Medium | 与 #1 同源；Linux 上 `remove` 成功掩盖了问题，但若 POSIX 删除失败（权限/只读 FS）同样会静默留下旧段。建议 `Reset` 检查 `error_code` 并失败即报错/重试。 |
| 4 | doc33 计划的 `verify_dir1.sh` / `verify_dir1_slo.sh` 不存在 | Medium | C8 DoD #4/#5（dir1 静态门禁、SLO 脚本）在本树**无法执行**；本次按 lead 指令用 `verify_phase6.sh --static-only` + `verify_phase5.sh --no-static` + `crash_points --gtest_repeat=2` + docs lint 替代。 |
| 5 | after 基线三重复验 / 回滚演练未做 | Medium | doc33 C8 DoD #10/#11；`artifacts/rollback/` 下**无 `dir1_c8_after_*`**（只有 C0 的 `dir1_c0_20261128`），回滚演练（C0 恢复→quick CI）未执行——不在本任务范围，需 C8 收口任务补。 |
| 6 | `readyz` 两入口未统一 | Low | 实测代码：`src/bustub_replica/replica_builder.cpp` 的 `/readyz` 只判 `Fenced()`；`tools/replicationd/replicationd.cpp` 判 `LeaderId() >= 0`（doc33 G3 要求统一为 `!fenced && LeaderId() >= 0`，未见落地）。 |
| 7 | ci.sh 的 per-target sanitizer 日志不持久 | Low | `/tmp` 是 tmpfs，WSL VM 空闲停机后 ci.sh 的 `/tmp/ci_{asan,tsan,ubsan}_*.log` 丢失；已用 [`run_sanitizer_evidence.sh`](run_sanitizer_evidence.sh) 把同口径结果持久化到本目录（属二次执行，权威结论仍以 ci.sh 阶段输出为准）。 |
| 8 | 非 git 仓库 | Low | 工作区无 `.git`，无法用 `git diff` 证明零改动；改用 `find src test tools -newermt <start>`（结果 0 文件）+ CMake 文件 sha256 记录。 |
| 9 | 并行 docs 任务写入 | Low | `docs/整合/35_…完成报告.md` 在本验证期间由兄弟任务创建，docs 文件数 72→73；不影响代码与 CI 结论。 |

---

## 8. 与 doc33 计划的偏差（登记，不隐瞒）

1. **阶段接线**：实际 18 阶段 = 原 16 + `crash matrix gate` + `crash matrix (POSIX real-crash)`；
   doc33 §5.2 设想的 `dir1 static gate` / `dir1 slo` 阶段**未落地**（`scripts/linux/verify_dir1*.sh` 不存在）。
2. **TARGETS=63**（既有 54 + 新增 9）；doc33 §5.2 写的是 57（`read_consistency_test`/`recovery_e2e_test` 未新增），
   实际新增为：`crash_points_test`、`crash_matrix_smoke_test`、`wal_ack_durability_test`、`query_read_index_test`、
   `snapshot_atomicity_test`、`install_atomicity_test`、`recovery_determinism_test`、`term_vote_lease_safety_test`、`sql_rpc_version_test`。
3. **Windows 试计划**：doc33 §5.3 写 `crash_points_test.cpp` 整文件 `#if !defined(_WIN32)`、Windows 0 用例；
   实际实现是**逐用例 `GTEST_SKIP`**（34 用例，4 非崩溃负向用例照常执行、30 SKIP），效果等价且信息更多。
4. **after 基线/回滚演练/verify_dir1/SLO** 未做（见 §7 #4/#5）。
5. 本次 C8 是**纯验证**：未产出 after 基线、未改文档数字（回填 `docs/整合/32/34` 由 C8 收口任务负责）。

---

## 9. 唯一改动面（证明"只验证"）

- `src/`、`test/`、`tools/`：`find … -newermt "2026-11-29 05:22:00" -type f` → **0 个文件**。
- 根 `CMakeLists.txt`、`test/CMakeLists.txt`、`src/CMakeLists.txt`、`src/replication/CMakeLists.txt`、`src/bustub_replica/CMakeLists.txt`
  sha256（本次记录）：
  - `1e2e98878909077b08657945cac89c29b3e76ac64de8a662a1038fce923f3b99  CMakeLists.txt`
  - `f6f0ec08d767911d9700358a2773c0c4e8a40bc384daa69907aa5f3a1246ae4b  test/CMakeLists.txt`
  - `b2ee32daca32ba7f6e070549a074308411010baea3cec15ebff0fd8a1feb92d7  src/CMakeLists.txt`
  - `33dd627fb11db9c5ae0f942893f41e952b7be6cc4a514d9cf4372a5744a6f9ff  src/replication/CMakeLists.txt`
  - `2b55d8f4138695b22712ca89f567bde4beab61693a721876fa360c07973727f0  src/bustub_replica/CMakeLists.txt`
- `build/`（7.7 G）仅重新 configure + 增量构建（`build.ninja` 重新生成，含新增 target），**未删除**；`build-linux/`（6.6 G）保留。
- 本任务写入仅为 `artifacts/ci/dir1_c8/**`（证据包）。

---

## 10. 证据文件清单（`artifacts/ci/dir1_c8/`）

| 文件/目录 | 内容 |
|---|---|
| [`SUMMARY.md`](SUMMARY.md) | 本文 |
| [`linux_full_ci.log`](linux_full_ci.log) / [`.start`](linux_full_ci.start) | 全量 CI（18 阶段）完整输出 |
| [`linux_quick_ci.log`](linux_quick_ci.log) / [`.start`](linux_quick_ci.start) | quick CI（10 阶段）完整输出 |
| [`linux_unit_logs/`](linux_unit_logs/) | 63 个 target 的逐 target gtest 日志（quick 阶段，与全量同二进制） |
| [`linux_base_counts.tsv`](linux_base_counts.tsv) | 63 target 逐 target 用例数/通过/跳过 |
| [`env_linux.txt`](env_linux.txt) | WSL 环境（内核/16 vCPU/gcc 15.2.0/cmake 4.2.3/lcov 2.0-1/valgrind 3.26.0） |
| [`windows_configure.log`](windows_configure.log) | Windows 重新 configure `build/` |
| [`windows_build63.log`](windows_build63.log) | Windows 63 target 构建（305 步） |
| [`win_tests/run1/`](win_tests/run1/) | Windows 63 target 测试：`console.log`、`summary.tsv`、逐 target `.log`/`.xml`、`exe_sha256.txt`、skips/failures 明细 |
| [`win_tests/rerun/`](win_tests/rerun/) | 4 个失败 target 的隔离复跑完整日志 |
| [`posix_only_inventory.tsv`](posix_only_inventory.tsv) | 54 个 POSIX-only 用例 + 1 个 Windows-only stub |
| [`p6_static.log`](p6_static.log) | `verify_phase6.sh --static-only` |
| [`p5_dynamic.log`](p5_dynamic.log) | `verify_phase5.sh --no-static`（3 节点 e2e） |
| [`crash_points_repeat2.log`](crash_points_repeat2.log) | `crash_points_test --gtest_repeat=2` |
| [`lint_docs.log`](lint_docs.log) | docs lint |
| [`asan_logs/`](asan_logs/)、[`tsan_logs/`](tsan_logs/)、[`ubsan_logs/`](ubsan_logs/)、[`valgrind_logs/`](valgrind_logs/) | 补充 sanitizer 复跑的逐 target 持久化日志 |
| [`sanitizer_evidence.txt`](sanitizer_evidence.txt)、[`tsan_flake_rerun.log`](tsan_flake_rerun.log) | sanitizer 汇总 / TSan flake 隔离 3 轮 |
| [`run_step4_wsl.sh`](run_step4_wsl.sh)、[`run_sanitizer_evidence.sh`](run_sanitizer_evidence.sh)、[`run_tests63_win.sh`](run_tests63_win.sh)、[`rerun_failed_win.sh`](rerun_failed_win.sh)、[`rerun_tsan_chunked.sh`](rerun_tsan_chunked.sh)、[`scan_posix_only_c8.py`](scan_posix_only_c8.py)、[`targets63.txt`](targets63.txt) | 可复跑脚本与 target 清单 |

---

## 11. 复现命令（关键）

```bash
# WSL（仓库在 /mnt/c/Users/Administrator/Desktop/bustub-master）
cd /mnt/c/Users/Administrator/Desktop/bustub-master
bash scripts/linux/ci.sh                       # 全量（18 阶段，约 10 min）
bash scripts/linux/ci.sh --quick               # 快速（10 阶段，约 1 min）
bash scripts/linux/verify_phase6.sh --static-only
bash scripts/linux/verify_phase5.sh --no-static
./build-linux/test/crash_points_test --gtest_repeat=2 --gtest_brief=1
python3 scripts/lint_docs.py
bash artifacts/ci/dir1_c8/run_sanitizer_evidence.sh   # 补充持久化复跑（可选）

# Windows（MSYS bash）
CMAKE="C:/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
"$CMAKE" -S . -B build -G Ninja
"$CMAKE" --build build -j 8 --target $(cat artifacts/ci/dir1_c8/targets63.txt)
bash artifacts/ci/dir1_c8/run_tests63_win.sh run1
bash artifacts/ci/dir1_c8/scan_posix_only_c8.py     # 需 Windows Python
```

---

## 12. 环境

| 平台 | 环境 |
|---|---|
| WSL（Linux） | `Linux 6.18.40.1-microsoft-standard-WSL2` x86_64，16 vCPU；Ubuntu；g++ 15.2.0；CMake 4.2.3；Ninja；lcov 2.0-1；valgrind 3.26.0；Python 3.14.4 |
| Windows | Windows `10.0.26200.9457`，16 vCPU；MinGW g++ 13.2.0；CMake 3.31.6-msvc6；Ninja；Python 3.13（`D:\anaconda`） |
| 仓库 | `/mnt/c/Users/Administrator/Desktop/bustub-master`（Windows `C:\Users\Administrator\Desktop\bustub-master`），**无 git 仓库** |
