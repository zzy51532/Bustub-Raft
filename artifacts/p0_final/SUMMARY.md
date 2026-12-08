# P0 最终验证汇总（`artifacts/p0_final/`）

> **依据**：[`docs/整合/37_未完成项优先级与执行计划.md`](../../docs/整合/37_未完成项优先级与执行计划.md) §2 P0-1…P0-6；
> 完成口径：[`docs/整合/39_P0完成与回滚基线报告.md`](../../docs/整合/39_P0完成与回滚基线报告.md)。
> **任务**：P0-1…P0-6 全部完成后的**最终验证**（只验证、不改实现）：WSL 全量 CI、Windows 构建与
> 非 POSIX 测试、静态门禁 / backup / PITR / recovery e2e、文档回填。
> **执行者**：子代理 `p0-final-verify`；**日期**：2026-11-29 23:28 – 2026-11-30 00:1x（Asia/Shanghai）。
> **边界**：**未改任何源码 / CMake / CI 脚本**（验证期间 `src/`、`test/`、`tools/`、根 `CMakeLists.txt`
> 新增修改文件数 = 0）；**未删除任何 build 目录**（`build/`、`build-linux/`、`build-asan/`、
> `build-tsan/`、`build-ubsan/`、`build-cov/` 全部保留，`build/` 按任务要求重新 configure+构建）。
> 写范围：`artifacts/p0_final/**` + `docs/整合/37`、`docs/整合/00_总纲` 的 P0 状态回填。
> **结论**：**全部验证项 PASS，产品侧失败 0。** Linux/WSL 全量 CI **19/19 阶段、64/64 target、
> 567 例 0 失败**（退出码 0，28m17s）；Windows **64/64 target 构建 0 error、514 例 0 失败**
> （2 轮一致）；4 类 sanitizer / Valgrind **0 报错**；coverage 门禁 **PASS**；静态门禁、backup ×3、
> PITR e2e、recovery e2e 全 PASS。

---

## 1. 结论速览

| # | 验证项 | 结果 | 证据 |
|---|---|---|---|
| 1 | WSL 串行 `bash scripts/linux/ci.sh`（全量） | **PASS：19/19 阶段、64 target、567 例**（561 PASS + 6 SKIP + 0 FAIL），**退出码 0**，耗时 **1697 s（28m17s）** | [`logs/wsl_ci_full.log`](logs/wsl_ci_full.log)、[`logs/wsl_ci_full.rc.txt`](logs/wsl_ci_full.rc.txt) |
| 2 | 单测（build-linux，64 target） | **561 通过 / 6 跳过 / 0 失败**；6 个跳过均为 harness child-only 设计 | [`logs/tmp_ci/`](logs/tmp_ci/)、[`logs/ci_aggregate.json`](logs/ci_aggregate.json) |
| 3 | ASan（64 target，`detect_leaks=1`） | **64/64 rc=0，0 个 `AddressSanitizer`/`LeakSanitizer` marker** | 同上 |
| 4 | TSan（64 target） | **64/64 rc=0，0 个 `WARNING: ThreadSanitizer`** | 同上 |
| 5 | UBSan（64 target） | **64/64 rc=0，0 个 `runtime error:`** | 同上 |
| 6 | Valgrind memcheck（`replication_protocol_test`） | **10/10 用例通过；0 errors / 0 leaks**（definitely/indirectly/possibly lost 全 0） | [`logs/tmp_ci/ci_valgrind.log`](logs/tmp_ci/ci_valgrind.log) |
| 7 | coverage（`src/replication` + 8 个新增文件） | `src/replication` **84.9%（8534/10050）≥83.7**；新增 8 文件 **89.3%（3407/3815）≥80**；`src/bustub_replica` 77.7%（2248/2895）、合并 83.3%（10782/12945）；**门禁 PASS** | [`logs/tmp_ci/ci_cov*.info`](logs/tmp_ci/) |
| 8 | Windows `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo` | **rc=0**（4 s）；`build/` 由 63 → **64 target** | [`logs/win_configure.log`](logs/win_configure.log)、[`logs/win_configure.rc.txt`](logs/win_configure.rc.txt) |
| 9 | Windows 构建 64 target | **121/121 步、rc=0、0 error**（140 s）；**64/64 exe 存在** | [`logs/win_build64.log`](logs/win_build64.log)、[`logs/win_build64.rc.txt`](logs/win_build64.rc.txt) |
| 10 | Windows 跑 64 target（每进程独立 TEMP） | **run1 = run2**：**514 例：454 PASS / 0 FAIL / 60 SKIP**；64/64 rc=0；8 个 target 在 Windows 上 0 用例（整文件 POSIX-only） | [`win_tests/`](win_tests/)、[`win_tests_run2/`](win_tests_run2/)（含 64 份 XML） |
| 11 | `verify_dir1.sh --static-only` | **PASS=6 / FAIL=0**（P0 文件、28 崩溃点、disk 25、61 API、wire、readyz、CI 接线） | [`logs/verify_dir1_static.log`](logs/verify_dir1_static.log) |
| 12 | `verify_phase6.sh --static-only` | **PASS**（4 checks：Phase 6 20 文件 / disk 25 / 65 声明-61 兼容 API / S3 契约 / CI 接线） | [`logs/verify_phase6_static.log`](logs/verify_phase6_static.log) |
| 13 | `verify_backup.sh` ×3 | **3/3 PASS**（3 s / 1 s / 2 s；快照备份 + 恢复闭环 + 备份后写不可见） | [`logs/verify_backup_run{1,2,3}.log`](logs/) |
| 14 | `verify_pitr.sh`（真实 3 节点 SQL → 快照 → `file://` 归档 → backup/PITR index+time → 重启 Query → C4 FENCE 负例） | **PASS：64 条断言 0 失败**（12 s） | [`logs/verify_pitr.log`](logs/verify_pitr.log)、[`verify_pitr_work/`](verify_pitr_work/) |
| 15 | `recovery_e2e_test`（`BUSTUB_PITR_BIN` 指向 `build-linux/bin/bustub-pitr`） | **5 passed / 1 skipped（按设计 harness-only）/ 0 failed**（2 s） | [`logs/recovery_e2e.log`](logs/recovery_e2e.log) |
| 16 | `python scripts/lint_docs.py`（文档回填后） | **PASS：77 个文件，链接/围栏/符号引用通过，rc=0** | [`logs/lint_docs.log`](logs/lint_docs.log) |

> **一句话**：P0 六项完成后的最终验证在 Linux/WSL 与 Windows 两侧均未发现产品失败；
> 唯一"跳过"都是平台/harness 设计（POSIX-only 编译掉、child-only 用例、Windows 无 `bustub-pitr` 二进制），
> 不是失败。**"0 失败"的边界见 §6/§7，不能据此声称 Windows 与 Linux 全平台等价。**

---

## 2. WSL 全量 CI（`scripts/linux/ci.sh`，19/19 PASS）

- **环境**：WSL2 Ubuntu（`Linux 6.18.40.1-microsoft-standard-WSL2`，x86_64，16 vCPU）；
  g++ 15.2.0、CMake 4.2.3、Ninja 1.13.2、lcov 2.0-1、Valgrind 3.26.0、Python 3.14.4；
  仓库路径 `/mnt/c/Users/Administrator/Desktop/bustub-master`（见 [`logs/wsl_env.txt`](logs/wsl_env.txt)）。
- **运行**：串行执行（`ci.sh` 内部逐 target 串行跑测试），起止
  **2026-11-29 23:32:00 → 2026-11-30 00:00:17**，耗时 **1697 s（28m17s）**，退出码 **0**，
  CI summary 末行 `RESULT: PASS`；**无 `FAILED`、无 `FLAKY-RETRY` 行**。
- **耗时说明（非回归）**：`build-linux` 已是 P0 完成态（`ninja: no work to do.`）；耗时主要来自
  ASan / TSan / UBSan / coverage 4 个构建目录在 P0 源码变更后各重建 **129 条编译/链接边**
  （C8 时 9m49s 是 5 个目录全 warm 的时点）。

### 2.1 19 个阶段（CI summary 逐阶段）

| # | 阶段 | 结果 | 备注 |
|---|---|---|---|
| 1 | build (RelWithDebInfo) | ok | build-linux，64 target 已是最新；`build (pitr cli)` 子项 ok（`bustub-pitr`） |
| 2 | unit tests | ok | 64/64 target，567 例（561 PASS + 6 SKIP + 0 FAIL） |
| 3 | layer check | ok | core 不依赖 test harness / `bustub_replica` |
| 4 | docs check | ok | **77 个文件**（链接/围栏/符号引用） |
| 5 | format check | ok（**skipped**） | `clang-format 未安装` → 跳过（环境既定，见 §6） |
| 6 | p6 static gate | ok | 见 §4 |
| 7 | dir1 static gate | ok | 见 §4 |
| 8 | crash matrix gate | ok | 28 点 = 25 真崩 + 3 等价覆盖；doc34 P6/F6/S5/I7/A4 齐 |
| 9 | crash matrix (POSIX real-crash) | ok | 7 个崩溃矩阵 target 真崩复跑全 PASS（见 §2.3） |
| 10 | online backup | ok | `verify_backup.sh`（CI 内 1 次） |
| 11 | p6 pitr e2e | ok | `bustub-pitr-test` **21/21** + `pitr_test.py` **15/15** |
| 12 | p4 deployment drills | ok | `verify_p4.sh`：23500 端口 3 节点部署/重启演练 PASS |
| 13 | p5 fault injection + soak | ok | `verify_p5.sh`：24200 端口故障注入 + 20 s soak PASS |
| 14 | stress (repeat + shuffle) | ok | `tcp_robustness_test` ×10 + `replication_protocol_test` ×10 全 PASS |
| 15 | ASan (Debug) | ok | 64 target，0 报错（见 §2.2） |
| 16 | TSan (data races) | ok (0 races) | 64 target，0 个 TSan warning |
| 17 | UBSan (undefined behavior) | ok | 64 target，0 个 `runtime error:` |
| 18 | valgrind (memcheck) | ok | 0 errors / 0 leaks |
| 19 | coverage + coverage gate | PASS | 见 §2.2 |

### 2.2 sanitizer / Valgrind / coverage 数字

| 阶段 | target | 用例 | 失败 | 关键指标 |
|---|---:|---:|---:|---|
| base（RelWithDebInfo） | 64 | 567 | 0 | 6 SKIP（harness child-only） |
| ASan | 64 | 567 | 0 | `ERROR: AddressSanitizer/LeakSanitizer` **0** 处 |
| TSan | 64 | 567 | 0 | `WARNING: ThreadSanitizer` **0** 处 |
| UBSan | 64 | 567 | 0 | `runtime error:` **0** 处 |
| coverage（执行 64 target） | 64 | 567 | 0 | 行覆盖见下 |
| Valgrind memcheck | 1（`replication_protocol_test`） | 10 | 0 | **ERROR SUMMARY: 0 errors**；definitely/indirectly/possibly lost **0** |

coverage 逐口径（从 `lcov` info 重新累加复核，与 CI summary 一致）：

| 口径 | 行覆盖 | 门禁 | 判定 |
|---|---|---|---|
| `src/replication` | **84.9%（8534/10050）** | ≥83.7% | PASS |
| P6/P7 新增 8 文件 | **89.3%（3407/3815）** | ≥80% | PASS |
| `src/bustub_replica`（只报告） | 77.7%（2248/2895） | 无 | — |
| 合并（只报告） | 83.3%（10782/12945） | 无 | — |

### 2.3 单测跳过与崩溃矩阵复跑

- **6 个 SKIP**（每个 target 恰好 1 例，均为"只由 CrashHarness 子进程调度"的 child-only 用例，
  直接运行时按设计跳过）：`crash_matrix_smoke_test`、`crash_points_test`、`install_atomicity_test`、
  `recovery_e2e_test`、`snapshot_atomicity_test`、`wal_ack_durability_test`。
- **crash matrix (POSIX real-crash)** 的 7 个 target 单独复跑：`crash_points_test` 33 PASS（+1 SKIP）、
  `crash_matrix_test` 4 PASS、`crash_matrix_smoke_test` 7 PASS（+1 SKIP）、`wal_ack_durability_test`
  11 PASS（+1 SKIP）、`snapshot_atomicity_test` 10 PASS（+1 SKIP）、`install_atomicity_test` 9 PASS
  （+1 SKIP）、`recovery_determinism_test` 7 PASS。

---

## 3. Windows 构建与 64 target 运行

- **环境**：Windows 10.0.26200.9457，16 vCPU；**MinGW g++ 13.2.0**、CMake 3.31.6-msvc6、
  Ninja 1.12.1、Python 3.13.5（见 [`logs/win_env.txt`](logs/win_env.txt)）。
- **configure**：`cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo` → **rc=0，4 s**
  （沿用既有 `build/` cache 的 MinGW 工具链；`build/` **未删除**，只重新 configure/构建）。
- **构建**：`cmake --build build -j 8 --target <64 target>` → **121/121 步 rc=0，0 error**，140 s；
  64/64 exe 存在（sha256 清单见 [`win_tests/exe_sha256.txt`](win_tests/exe_sha256.txt)）。
- **运行**：每个 target 一个进程、**独立 TEMP/TMP**（`%TEMP%\p0_final_win\<target>`），
  `timeout 300`，`--gtest_brief=1`；共跑 **2 轮**（第二轮带 64 份 gtest XML）：

| 指标 | run1 | run2（XML 轮） |
|---|---:|---:|
| target 数 | 64 | 64 |
| rc≠0 / MISSING | **0 / 0** | **0 / 0** |
| 注册用例（gtest 计数） | **514** | 514 |
| PASS | **454** | 454 |
| **FAIL** | **0** | **0** |
| SKIP | **60** | 60 |
| 0 用例 target（整文件 POSIX-only 编译掉） | 8 | 8 |

> 两轮逐 target `(ran, passed, failed, skipped)` **完全一致（diff=0）**；
> `514 = Linux 567 − 54 个 POSIX-only 编译掉 + 1 个 Windows-only 替身用例`，数字自洽
> （POSIX-only 静态盘点见 [`posix_only_inventory.tsv`](posix_only_inventory.tsv)：
> **54 例 / 18 target**；Windows-only stub 1 例）。

### 3.1 平台 skip 明细（不是失败）

| target | ran | passed | skipped | 说明 |
|---|---:|---:|---:|---|
| crash_points_test | 34 | 4 | **30** | 真崩用例需 POSIX fork/exec harness，Windows 运行期 GTEST_SKIP |
| install_atomicity_test | 10 | 3 | **7** | 同上（child/cluster 崩溃用例） |
| snapshot_atomicity_test | 11 | 5 | **6** | 同上 |
| crash_matrix_smoke_test | 8 | 3 | **5** | 同上 |
| recovery_e2e_test | 6 | 3 | **3** | 真崩 1 例 + `bustub-pitr` 进程级 PITR 1 例（Windows 无该二进制）+ harness-only 1 例 |
| wal_ack_durability_test | 12 | 10 | **2** | 同上 |
| s4_lifecycle_regression_test | 7 | 5 | **2** | 平台差异 |
| replication_concurrency_test / replication_protocol_test / symmetric_raft_test | 1 | 0 | 1 各 | 整文件级 POSIX-only 语义 |
| wal_file_test / object_store_test | 9/31 | 8/30 | 1 各 | 平台差异 |
| **合计** | **514** | **454** | **60** | 0 失败 |

- **8 个 0 用例 target**（Windows 上整文件被 `#if !defined(_WIN32)` 编译掉）：
  `auth_test`、`multi_node_test`、`crash_matrix_test`、`append_batch_test`、`prevote_test`、
  `fault_rpc_test`、`cluster_faults_test`、`sql_rpc_version_test`。
- **P0-3 声称修复的 5 个 Windows 失败用例，本轮全部 PASS**（来自 run2 XML 逐用例状态）：
  `wal_timeline_test.PathForWalDir`、`object_store_test.LocalStoreRejectsUnusableRoot`、
  `object_store_test.ParseRejectsUnsafeUriShapes`、`crash_matrix_smoke_test.FaultyFsInjectsFiniteFailures`、
  `install_atomicity_test.InstallBaseFailureFencesNodeUntilRestart`；P0-1 新增用例
  `wal_log_test.ResetReportsRemoveFailureAndCreatesNoNewSegment` 亦 PASS
  （对比 C8 基线：Windows 495 例 / 433 PASS / **5 FAIL** / 57 SKIP）。

---

## 4. 静态门禁 / backup / PITR / recovery e2e（手工复跑，WSL）

| 项 | 命令 | rc | 耗时 | 关键结果 |
|---|---|---:|---:|---|
| dir1 静态门禁 | `bash scripts/linux/verify_dir1.sh --static-only` | 0 | <1 s | `checks: PASS=6 FAIL=0`；P0 文件 / 28 崩溃点 / disk 25 / 61 API / wire / readyz / CI 接线 |
| Phase 6 静态门禁 | `bash scripts/linux/verify_phase6.sh --static-only` | 0 | <1 s | `PASS (static only; 4 checks)`；Phase 6 20 文件 / disk 25 / 65 声明-61 兼容 API / S3 契约 / CI |
| 在线备份 ×3 | `bash scripts/linux/verify_backup.sh` | 0/0/0 | 3 s / 1 s / 2 s | 3/3 `ALL PASS：在线快照备份 + 恢复闭环`；C4 HST1 留档断言通过 |
| PITR e2e | `bash scripts/linux/verify_pitr.sh` | 0 | 12 s | `RESULT: PASS`；**64 条 PASS 断言 / 0 失败**：`--target-index`、`--target-time`（timeline 解析到 index）、HST1 term 不回退、崩溃重启一致、C4 FENCE 两个负例（缺 HST / term 回退） |
| recovery e2e | `BUSTUB_PITR_BIN=build-linux/bin/bustub-pitr ./build-linux/test/recovery_e2e_test` | 0 | 2 s | **5 passed / 1 skipped（harness-only，按设计）/ 0 failed**：WAL 恢复、快照恢复、term 不回退、POSIX 真崩恢复、进程级 PITR |

逐项数字见 [`logs/step3_results.tsv`](logs/step3_results.tsv)；PITR 产物（真实 WAL / 归档 /
FENCE 负例目录）保留在 [`verify_pitr_work/`](verify_pitr_work/)。

---

## 5. 失败报告

**产品侧失败：0。** 验证期间未出现任何 target rc≠0、`FAILED` 断言、sanitizer marker、
Valgrind error 或门禁 FAIL。若把下列任一出现视为失败，本轮均未触发：
`RESULT: FAILED` / `FAILED:` / `FLAKY-RETRY` / `ERROR: AddressSanitizer|LeakSanitizer` /
`WARNING: ThreadSanitizer` / `runtime error:` / Valgrind `ERROR SUMMARY` 非 0 / coverage gate FAILED /
Windows rc≠0 或 `FAILED` 用例 / 静态门禁 FAIL。

**非产品性失败 / 明确跳过（如实登记，不计为通过）：**

| 项 | 状态 | 原因 / 影响 |
|---|---|---|
| CI `format check` | **skipped** | 环境未安装 clang-format（脚本打印 `[format] skipped`）；CI 记为 ok 但**未真正格式化校验** |
| Windows `recovery_e2e_test` 的 PITR 子用例 | **SKIP** | Windows `build/bin/` 无 `bustub-pitr.exe`（本轮未构建该 target）；PITR 由 Linux 侧 `p6 pitr e2e` + `verify_pitr.sh` 覆盖 |
| Windows 真崩 / child-only / POSIX-only 用例 | **60 SKIP + 54 编译掉 + 8 个 0 用例 target** | 平台语义（`fork`/socket/文件语义）差异，按设计跳过；**不是放宽断言** |
| coverage 的 49 条 `libgcov ... different checksum` | **告警** | `build-cov` 增量重建后旧 `.gcda` 校验和变化（49 个对象）；随后 64 target 全量重跑重新生成，最终数字仍从本次执行累加，门禁 PASS。**不是 clean-build 覆盖率**，口径见 §6 |
| Windows 未跑 ASan/TSan/UBSan/Valgrind/coverage | 未覆盖 | 本轮任务范围为"构建 + 非 POSIX 测试"；Windows sanitizer 本就不在 CI |
| `verify_dir1_slo.sh` | **仍不存在** | P0-5 已登记未交付（RPO/RTO/metrics SLO 断言）；不属于 P0-1…P0-6 验收，但残留 |

---

## 6. 边界（不能从本轮结果推出的结论）

1. **"Windows 0 失败" ≠ "Windows 全绿 / 全平台等价"**：54 个 POSIX-only 用例整文件编译掉、
   60 例运行期 SKIP、8 个 target 0 用例；Windows 未跑 sanitizer/Valgrind/coverage/PITR e2e。
2. **"TSan 0 races / Valgrind 0 errors"** 是**当前测试矩阵与测量条件**下的观测值，不能推出"没有并发 bug"。
3. **"coverage 84.9%"** 是增量构建下 64 target 全量重跑的累加口径（见 §5 libgcov 告警），
   不是 clean rebuild 的独立测量；分支覆盖仍无门禁。
4. **PITR 边界**：`verify_pitr.sh` 已覆盖 `--target-index` 与 `--target-time`（本轮 PASS），但
   ① 该脚本**未接入 `ci.sh`**（CI 的 `p6 pitr e2e` 是 `pitr_test.py`/`bustub-pitr-test`，不含真实 3 节点 + `file://` 归档）；
   ② 对象存储仅 `file://` 本地 adapter；③ 小集群 WAL 未达段轮转阈值，WAL 归档按 GC 语义在停机后复制
   （P0-6 已登记，与 P0-6 边界一致）。
5. **Windows PITR / 真崩恢复未验证**：`bustub-pitr` 无 Windows 二进制；真崩用例依赖 POSIX harness。
6. **flake 根因未消除**：本轮 0 次 `FLAKY-RETRY`，但 CI 仍保留 3 个 flake target 的"最多 3 次重试"
   隔离机制（P1-4）。
7. **无 git 仓库**：工作区不是 git 仓库，无法给出 commit diff；回滚依赖
   [`artifacts/rollback/p0_after_20261129/`](../rollback/p0_after_20261129/MANIFEST.md)（108 文件基线）
   与 [`dir1_c0_to_p0.patch`](../rollback/patches/dir1_c0_to_p0.README.md)（见文档 39）。
8. **静态门禁是"不变量"门禁**：disk 25 / 61 API / wire 常量逐字节不变（PASS），证明 P0 改动未越界；
   它不证明功能正确性，功能正确性由本轮测试/CI 覆盖。

---

## 7. 文档回填与 lint

- `docs/整合/37_未完成项优先级与执行计划.md`：P0-1…P0-6 逐项补 **状态 / 证据 / 最终验证** 回填，
  并新增 §2.7 "P0 最终验证（2026-11-30）" 汇总表（链接本文）。
- `docs/整合/00_总纲.md`：更新数字口径为 **64 target / 567 用例 / 19 阶段**，补 P0 完成口径
  （P0-1…P0-6 全部交付 + 最终验证 PASS，链接文档 39 与本文），并收紧 Windows 相关"不能声称"表述。
- `python scripts/lint_docs.py`：**PASS：77 个文件，链接/围栏/符号引用通过，rc=0**
  （结果见 [`logs/lint_docs.log`](logs/lint_docs.log)）。

**写范围核对**：验证窗口（2026-11-29 23:28 起）内 `src/`、`test/`、`tools/`、根 `CMakeLists.txt`、
`scripts/` 的**修改文件数 = 0**；`docs/` 仅上述 2 个文件被回填；`artifacts/` 下仅 `p0_final/` 为新增
证据目录（`verify_backup.sh` 按其默认 `WORK_DIR` 重建了运行期目录 `artifacts/backup-verify/`，
非证据覆盖）；`build/`、`build-linux/`、`build-asan/`、`build-tsan/`、`build-ubsan/`、`build-cov/`
6 个目录**全部保留**（`build/` 按任务要求重新 configure + 增量构建，63 → 64 target）。

---

## 8. 复跑命令

```bash
# WSL（仓库在 /mnt/c/Users/Administrator/Desktop/bustub-master）
bash scripts/linux/ci.sh                                   # 全量：19 阶段 / 64 target
bash artifacts/p0_final/run_step3_wsl.sh                   # dir1+p6 静态门禁 + backup×3 + PITR + recovery_e2e
python3 scripts/lint_docs.py

# Windows（MSYS bash）
bash artifacts/p0_final/run_windows_verify.sh              # configure + build 64 + 跑 64 target（独立 TEMP）
python artifacts/p0_final/scan_posix_only.py               # POSIX-only 用例盘点
bash artifacts/p0_final/run_windows_tests_rerun.sh         # 第 2 轮（带 XML）
python artifacts/p0_final/aggregate_ci_logs.py             # 从 CI 逐 target 日志聚合数字
```

---

## 9. 证据索引（`artifacts/p0_final/`）

| 路径 | 内容 |
|---|---|
| [`logs/wsl_ci_full.log`](logs/wsl_ci_full.log) / [`logs/wsl_ci_full.rc.txt`](logs/wsl_ci_full.rc.txt) | WSL 全量 CI 输出 / 退出码 0 + 耗时 1697 s |
| [`logs/wsl_env.txt`](logs/wsl_env.txt) | WSL 环境（内核 / gcc / cmake / ninja / lcov / valgrind / python） |
| [`logs/tmp_ci/`](logs/tmp_ci/) | CI 逐 target 日志 349 份（base/asan/tsan/ubsan/cov + pitr + p4/p5 + crash 复跑）与 5 份 lcov info |
| [`logs/ci_aggregate.json`](logs/ci_aggregate.json) | 64 target × 5 组逐 target 数字与 0 失败聚合 |
| [`logs/win_env.txt`](logs/win_env.txt) / [`logs/win_configure.log`](logs/win_configure.log) / [`logs/win_build64.log`](logs/win_build64.log) | Windows 环境 / configure / 构建 |
| [`win_tests/`](win_tests/) | Windows 第 1 轮：`summary.tsv`、64 份逐 target `.log`、`exe_sha256.txt`、skips/failures/0 用例明细 |
| [`win_tests_run2/`](win_tests_run2/) | Windows 第 2 轮：同上 + **64 份 gtest XML**（逐用例状态，用于 P0-3 用例复核） |
| [`posix_only_inventory.tsv`](posix_only_inventory.tsv) | 64 target 的 POSIX-only 用例静态盘点（54 例 / 18 target + 1 Windows-only） |
| [`logs/step3_results.tsv`](logs/step3_results.tsv) + [`logs/verify_*.log`](logs/) | 静态门禁 / backup ×3 / PITR / recovery_e2e 的 rc、耗时、完整日志 |
| [`verify_pitr_work/`](verify_pitr_work/) | PITR e2e 真实产物：节点数据、对象存储归档、PITR 恢复、C4 FENCE 负例 |
| [`logs/lint_docs.log`](logs/lint_docs.log) | 文档回填后的 `lint_docs.py` 结果 |
| 脚本 | [`run_wsl_ci_full.sh`](run_wsl_ci_full.sh)、[`run_step3_wsl.sh`](run_step3_wsl.sh)、[`run_windows_verify.sh`](run_windows_verify.sh)、[`run_windows_tests_rerun.sh`](run_windows_tests_rerun.sh)、[`scan_posix_only.py`](scan_posix_only.py)、[`aggregate_ci_logs.py`](aggregate_ci_logs.py) |
