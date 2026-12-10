# P2 最终验证与收口报告（P2-final，2026-12-02）

> **结论：P2 收口完成（验证通过；本批 0 行源码改动）。**
> ① Linux/WSL 全量 `ci.sh` **清缓存复跑 RESULT: PASS**（25 行汇总全绿；**58 target / 552 例 = 546 PASS + 6 SKIP + 0 FAIL**；
> ASan/TSan/UBSan 各 58/58、0 marker；Valgrind 0 errors；coverage **84.7% / 89.7%** 门禁 PASS）；
> ② legacy job（ON）**8 target / 35 例全绿**（`ci.sh` full 档内嵌 + 独立 `ci_legacy.sh` 各跑一次）；
> ③ 静态门禁 **8/8 PASS**（verify_dir1 6/0、verify_phase6 4 checks、format 118 clean、shape/naming 185 文件 0 新增、C1 442 文件 0 违规、lint_docs 94 文件、check_layers）；
> ④ Windows 默认 OFF：**58/58** target 构建、**501 例 = 443 PASS / 57 SKIP / 1 既有平台边界失败**（PITR e2e，P1 已登记）；
> ⑤ 61 兼容 API（65 声明/61 兼容）/ disk 25 / wire 常量 / 28 崩溃点 **逐项不变**；源码 639 文件 sha256 **前后完全一致**。
>
> **不强行变绿 / 如实披露**：首跑全量 CI 的 coverage 阶段红，根因是 `build-cov/` 中 P2-4 之前遗留的 **17 个孤儿 `.gcda`**
> 触发 lcov `range` 错误（非源码/用例/门禁问题）。处置=只删孤儿 `.gcda` 后按 ci.sh 同口径重算覆盖率（**未改 CI/门禁/源码**），
> 再清缓存复跑全量 CI 取绿；两次日志都在，见 §3.3 / §3.5。§9 如实列出 10 项残余。

| 项 | 值 |
|---|---|
| 阶段 | **P2-final：P2-0～P2-5c 最终验证与收口**（不改源码） |
| 日期 | 2026-12-02（Asia/Shanghai） |
| 验证对象 | 默认构建 `BUSTUB_ENABLE_LEGACY_REPLICATION=OFF`；`ci.sh TARGETS=58`；legacy 8 target/35 例 |
| Linux/WSL 环境 | WSL2 Ubuntu，内核 6.18.40.1-microsoft-standard-WSL2，16 核 / 15 GiB；gcc/g++ **15.2.0**、cmake **4.2.3**、ninja **1.13.2**、python **3.14.4**、lcov **2.0-1**、valgrind **3.26.0**、clang-format **19.1.5**（`install_clang_format.sh` 固定版） |
| Windows 环境 | Windows **10.0.26200.9457**；MSYS bash；MinGW-w64 **g++ 13.2.0**（非 MSVC/Windows SDK）+ cmake **3.31.6-msvc6**（VS2022 自带）+ Ninja **1.12.1**；RelWithDebInfo；legacy **OFF** |
| 仓库状态 | **无 `.git`**（非 git 仓库）；回滚依赖 `artifacts/rollback/P2_*_20261202/` 逐字节冻结快照 |
| 本批改动 | **0 行 `src/**`、`test/**`、`tools/**`、`CMakeLists.txt`**（见 §7）；仅文档回填 + 本证据目录 |
| 回滚/证据 | 本目录（`REPORT.md` + `_meta/run_*.sh` + `_meta/evidence/`）；各批回滚点见 `docs/整合/51_P2完成报告.md` §1 |

---

## 1. 任务与边界

1. **只在验证与收口层工作**：不改 C++ 源码、CMake、TARGETS、门禁脚本、基线文件；不删用例、不降断言、不降门禁阈值。
2. **数字口径固定**：默认 **58 target / 552 例**；legacy job **8 target / 35 例**。历史口径（P1-S9 65/572、P0 64/567、
   P2-3 时代 66/588）只作对照，不与本口径混用；回填文档时已显式标注"历史口径不得混用"。
3. **失败不掩盖**：首跑 coverage 红保留原始日志并写明根因与最小处置；Windows 既有平台边界失败与 1 次环境偶发均保留。
4. **可复现**：本目录 `_meta/run_wsl_full_ci.sh`（首跑）、`run_coverage_rerun.sh`（覆盖率重算）、`run_wsl_full_ci_rerun.sh`（清缓存复跑）、
   `run_static_gates.sh`（静态门禁）、`run_windows_off_build.sh`（Windows build+test）可重放。

---

## 2. 阶段一：Linux/WSL 全量 `ci.sh`（首跑）

- 命令：`wsl bash scripts/linux/ci.sh`（`run_wsl_full_ci.sh` 包装；RelWithDebInfo；含 ASan/TSan/UBSan/Valgrind/coverage + p4/p5 演练 + legacy job）
- 起止：**2026-12-02 11:23:45 → 12:13:43**，`duration_s=2998`（**49m58s**；含 4 套 sanitizer/coverage 目录的增量重建）
- 结果：`CI_RC=1`，汇总 24 行中 **22 行 ok、2 行红**（`coverage` 阶段与 `coverage gate` 判定行，同一根因：`coverage gate FAILED (line >=83.7%: 0; new-files >=80.0%: 0)`）
- 证据：[`_meta/evidence/linux_ci_full.log`](_meta/evidence/linux_ci_full.log) ·
  [`linux_ci_full.rc.txt`](_meta/evidence/linux_ci_full.rc.txt) ·
  [`linux_ci_full_summary.txt`](_meta/evidence/linux_ci_full_summary.txt) · 逐 target/阶段日志 **318 份**
  [`_meta/evidence/wsl_ci_logs/`](_meta/evidence/wsl_ci_logs/)

| 阶段 | 首跑结果 |
|---|---|
| build / build (pitr cli) / legacy decoupling | ok / ok / ok（OFF + 无 legacy target/符号） |
| unit tests | ok（58 target / **552 例 = 546 PASS + 6 SKIP + 0 FAIL**，0 次 flake 重试） |
| layer check / docs check | ok / ok |
| format check | ok（clang-format 19.1.5 真门禁） |
| code shape gate | ok（shape + naming + C1） |
| p6 static gate / dir1 static gate | ok / ok（dir1：PASS=6 FAIL=0） |
| crash matrix gate / crash matrix | ok（28 点：25 真崩 + 3 等价）/ ok（7 target 真崩复跑） |
| legacy job（ON） | ok（8 targets / 35 cases） |
| online backup / p6 pitr e2e | ok / ok（PITR C++ 21/21、Python 15/15） |
| p4 drills / p5 drills / stress x10 | ok / ok / ok |
| asan / tsan / ubsan | ok / ok (0 races) / ok — 各 58/58 target，0 marker |
| valgrind | ok（10/10，0 errors） |
| **coverage / coverage gate** | **FAILED / FAILED**（见 §2.1；非源码原因） |

### 2.1 首跑 coverage 红的根因（已定位，非源码/门禁回归）

- 现象：`lcov --capture` 中断，`/tmp/ci_cov_repl.info` 等产物为空 → 门禁行覆盖分母为 0；
- **根因**：`build-cov/` 保留了 **P2-4 之前**构建的 **17 个孤儿 `.gcda`**（`bustub_legacy_replication` 1 个 + 8 个 legacy 测试 ×（测试源+backtrace）2 个），
  P2-4 把它们移出默认构建后这些 `.gcda` 未被清理；lcov 读取时报
  `ERROR: (range) unknown line '488' in test/recovery/log_replication_test.cpp: there are only 487 lines`（源文件行数已变化），
  而 `ci.sh` 的 `--ignore-errors` 列表不含 `range`；
- **性质**：构建目录陈旧（跨 P2-4 target 集变更未清理 `build-cov`）导致的环境问题。**干净 checkout/CI 不会出现**；
  本批未改任何源码/门禁/阈值。

---

## 3. 阶段二：覆盖率重算（只删孤儿缓存，不改门禁）

脚本：[`_meta/run_coverage_rerun.sh`](_meta/run_coverage_rerun.sh)（复现 ci.sh 的 lcov 采集/提取/门禁计算口径）
证据：[`_meta/evidence/coverage_rerun/`](_meta/evidence/coverage_rerun/)（含孤儿清单 `orphan_gcda.txt`、各步 lcov 日志、`ci_cov*.info`）

| 步骤 | 结果 |
|---|---|
| 孤儿 `.gcda` 清理 | 删除 **17** 个（1 legacy 库 + 16 legacy 测试产物），build-cov 剩余 gcda 292 个 |
| `lcov --capture`（同 ci.sh 的 IGN 列表） | **rc=0**（仅剩 `source`/`inconsistent`/`count` 可忽略告警；`range` 错误消失） |
| 提取/合并（`src/replication/*`、`src/bustub_replica/*`、NEW_FILES 9 个） | rc=0 |
| 门禁判定（与 ci.sh 完全同式） | `src/replication` **84.7%**（7890/9317）≥83.7% **PASS**；新增文件 **89.7%**（3512/3917）≥80% **PASS** |

**覆盖率口径（P2 前后）**

| 口径 | P1-S9（65 target） | P2 终验（58 target + legacy OFF） | 门禁 |
|---|---|---|---|
| `src/replication` 行覆盖 | 84.8%（8508/10032） | **84.7%（7890/9317）** | ≥83.7% PASS |
| 新增文件行覆盖 | 89.5%（3467/3873） | **89.7%（3512/3917）** | ≥80.0% PASS |
| `src/bustub_replica`（仅报告） | 78.2% | **78.2%（2311/2955）** | — |
| 合并（仅报告） | 83.3% | **83.1%（10201/12272）** | — |

> 分母变化：legacy 移入 `src/legacy/` 后不再计入 `src/replication/*`，分母 **10,032→9,317（−715 行）**；覆盖率持平（−0.1pp）。
> 门禁阈值 83.7% **未重估、未下调**（是否按新分母重定阈值见 §9.3）。

---

## 4. 阶段三：全量 `ci.sh` 清缓存复跑（终态证据）

- 命令：`wsl bash scripts/linux/ci.sh`（`run_wsl_full_ci_rerun.sh`；覆盖率阶段已无陈旧缓存）
- 起止：**2026-12-02 12:36:14 → 12:45:59**，`duration_s=585`（**9m45s**，热构建缓存），`CI_RC=0`，**RESULT: PASS**
- 证据：[`_meta/evidence/linux_ci_full_rerun.log`](_meta/evidence/linux_ci_full_rerun.log) ·
  [`linux_ci_full_rerun.rc.txt`](_meta/evidence/linux_ci_full_rerun.rc.txt) ·
  [`linux_ci_full_rerun_summary.txt`](_meta/evidence/linux_ci_full_rerun_summary.txt) · 逐 target/阶段日志 **323 份**
  [`_meta/evidence/wsl_ci_logs_rerun/`](_meta/evidence/wsl_ci_logs_rerun/)

```
build (pitr cli)       ok
build                  ok
legacy decoupling      ok (OFF + no legacy target/symbol)
unit tests             ok
layer check            ok
docs check             ok
format check           ok (real, clang-format 19.1.5)
code shape gate        ok (shape + naming + C1)
p6 static gate         ok
dir1 static gate       ok
crash matrix gate      ok (28 pts: 25 real + 3 eq)
crash matrix           ok (7 targets)
legacy job             ok (8 targets / 35 cases, build-legacy ON)
online backup          ok
p6 pitr e2e            ok
p4 drills              ok
p5 drills              ok
stress x10             ok
asan                   ok
tsan                   ok (0 races)
ubsan                  ok
valgrind               ok
coverage               src/replication lines 84.7% (7890/9317); new-files 89.7% (3512/3917)
coverage detail        src/bustub_replica lines 78.2% (2311/2955); combined 83.1% (10201/12272)
coverage gate          PASS (line >=83.7%, new-files >=80.0%)

RESULT: PASS
```

### 4.1 用例口径（58 target / 552 例）

- 逐 target 台账：[`_meta/evidence/unit_targets_census.tsv`](_meta/evidence/unit_targets_census.tsv)（58 行）
  → `cases=552 passed=546 skipped=6 failed=0`（6 SKIP 均为 harness child-only 设计内）。
- 与 P2-4/P2-5c 台账逐 target 一致（TARGETS 逐字未变）；0 次 `FLAKY-RETRY`（3 个既有 flake target 本次首跑即过）。

### 4.2 sanitizer / valgrind / 演练阶段（复跑日志逐项核对）

| 项 | 结果 |
|---|---|
| ASan | 58/58 target 日志；0 个 `ERROR: AddressSanitizer/LeakSanitizer`；0 个 `[  FAILED  ]` |
| TSan | 58/58 target；0 个 `WARNING: ThreadSanitizer` |
| UBSan | 58/58 target；0 个 `runtime error:` |
| Valgrind memcheck | `replication_protocol_test` 10/10 PASS；`ERROR SUMMARY: 0 errors from 0 contexts` |
| p4 / p5 / online backup / PITR e2e | `[p4] PASS` / `[p5] PASS` / `ALL PASS：在线快照备份 + 恢复闭环` / `PITR TEST PASSED: 15/15`（另 C++ `bustub-pitr-test 21/21`） |
| stress（`--gtest_repeat=10 --gtest_shuffle`） | tcp_robustness 与 replication_protocol 均 PASSED |

---

## 5. 阶段四：legacy job（ON，8 target / 35 例）

- `ci.sh` full 档内嵌 `legacy replication job (ON)`：**ok（8 targets / 35 cases）**
- 独立复跑：`bash scripts/linux/ci_legacy.sh` → **PASS（8 target / 35 例全绿；51 s）**；
  log_replication 9 / replication_concurrency 1 / wal_file 9 / idempotency 4 / election 4 / snapshot 1 / partition 3 / compaction 4。
- 符号检查：`libbustub_legacy_replication.a` 含 **111** 个 `ReplicatedWal` 符号；ON 构建生产库无 legacy 类符号
  （`AttachReplicatedWal` 测试后门=1，设计内）；OFF 默认构建 0 legacy 符号。
- 证据：[`linux_ci_legacy.log`](_meta/evidence/linux_ci_legacy.log) / [`linux_ci_legacy.rc.txt`](_meta/evidence/linux_ci_legacy.rc.txt)。

---

## 6. 阶段五：静态门禁（文档回填后终验）

脚本：[`_meta/run_static_gates.sh`](_meta/run_static_gates.sh)；日志：[`_meta/evidence/gates/`](_meta/evidence/gates/)（`*_after.log` + `static_gates_rc_after.txt`）

| # | 命令 | 结果 | 关键计数 |
|---|---|---|---|
| 1 | `verify_dir1.sh --static-only` | **PASS（PASS=6 FAIL=0）** | S2 28 崩溃点（28 行/唯一/五类 6+6+5+7+4/3 等价/34 用例/7 target）；S3b disk **25/25**；S4b 公有声明 **65 = 兼容 API 61**；S4c 65 vs 65 逐字；S5 wire；S6 readyz；S7 CI 接线 |
| 2 | `verify_phase6.sh --static-only` | **PASS（4 checks）** | 含 C1 disk 25 与 A2/A3 61 API |
| 3 | `format_check.sh` | **ok** | 118 clean / 69 历史欠账未改动豁免（基线 187 条；clang-format 19.1.5；changed=0 new=0） |
| 4 | `code_shape_check.sh --check` | **ok** | 185 文件，0 处新增/变差；90 债文件基线豁免 |
| 5 | `naming_check.sh --check` | **ok** | 185 文件，0 新增命名违规；13 债文件 / 19 allow |
| 6 | `c1_static_gate.sh` | **ok** | `src/**` 442 文件，0 处 C1 违规 |
| 7 | `lint_docs.sh` | **ok** | **94 个文件**（含本轮新增/回填文档；链接/围栏/符号引用） |
| 8 | `check_layers.sh` | **ok** | core 不依赖 legacy harness（新路径 `src/legacy/replication`）；下层不依赖 `bustub_replica/*` |

> 说明：`verify_dir1` / `verify_phase6` 按既有口径跑 `--static-only`；动态 e2e（dir1/p6/crash matrix/pitr）由 `ci.sh` 阶段覆盖。
> 文档回填后再跑一次 `bash scripts/linux/ci.sh --quick` 复验：**RESULT: PASS（64 s，14 行汇总全 ok）**，
> 证据 [`_meta/evidence/linux_ci_quick_after_docs.log`](_meta/evidence/linux_ci_quick_after_docs.log) / `_summary.txt`。

---

## 7. 阶段六：Windows（MinGW 13.2.0 + Ninja，默认 OFF）

脚本：[`_meta/run_windows_off_build.sh`](_meta/run_windows_off_build.sh)；证据：[`_meta/evidence/windows/`](_meta/evidence/windows/)

**SDK / 工具链口径（记录）**

| 项 | 值 |
|---|---|
| 编译器 | MinGW-w64 **g++ 13.2.0**（`C:\mingw\mingw-w64-gcc-13.2-stable-r40`；**非 MSVC，不使用 Windows SDK 工具链**） |
| 构建系统 | cmake **3.31.6-msvc6**（VS2022 自带）+ Ninja **1.12.1**；generator=Ninja |
| 配置 | RelWithDebInfo；`BUSTUB_ENABLE_LEGACY_REPLICATION=OFF` |
| target 口径 | **58** 个（从 `scripts/linux/ci.sh` 的 `TARGETS` 提取，与 Linux 默认档逐字一致；legacy 8 个不在 Windows 构建内） |
| 宿主 | Windows **10.0.26200.9457**（`cmd ver`） |

**结果**

| 项 | 结果 |
|---|---|
| `cmake --build build -j8`（默认 target，含 reconfigure） | **RC=0**（26 步，35 s） |
| 显式构建 58 个测试 target（`EXCLUDE_FROM_ALL`） | **RC=0，58/58**（101 步，153 s；`build_census.txt` 记录 `missing=0`） |
| 关键 target | `startup_test` **11/11 PASS**；`replication_protocol_test` rc=0（1 个 POSIX 用例被 SKIP，其余条件编译掉） |
| 58 target 运行（clean 复跑） | **501 例 = 443 PASS / 57 SKIP / 1 平台边界失败**；0 断言失败；8 个 POSIX-only target 0 用例 |
| 唯一失败（既有） | `recovery_e2e_test` 的 PITR 进程级 e2e：MinGW `std::system()` 无法启动带引号的绝对可执行路径（**P1-S9 已登记，非 P2 引入**） |
| 偶发（已复跑证清） | 首轮 `snapshot_state_test.SaveAndLoadRoundTrip` 因 TEMP 目录 rename `Permission denied` 失败 1 次；clean 复跑 **10/10 PASS** |
| 未跑 | sanitizer / Valgrind / coverage / p4-p5 / PITR e2e（与历史口径一致） |

> 本报告采用 **clean 复跑**数字（`summary.tsv` / `summary_total.txt`：`targets=58 ran=501 passed=443 failed=0 skipped=57 bad_rc=1`）；
> 首轮（与 WSL lcov 并发 I/O）的偶发失败日志一并保留在 `windows/`，不删除。

---

## 8. 不变量与"零源码改动"证据

| 不变量 | 结果 | 证据 |
|---|---|---|
| 61 兼容 API | 65 公有声明 = 61 兼容，逐字等于基线；`verify_phase6` A3 同 | `gates/verify_dir1_static_after.log` / `verify_phase6_static_after.log` |
| disk 25 字节格式 | 25/25 文件 sha256 不变 | 同上（S3b） |
| wire 常量 | `kMagic=0x314C5242` / 帧头 `kProtocolVersion=3` / 单处写入+顺序 / `kReplicationVersion=0.4.0`+语义协议 4 | 同上（S5） |
| 28 崩溃点 | `kPointStatus` 28 行、五类 6+6+5+7/4、3 等价；CI 崩溃矩阵 gate 与 7 target 真崩复跑 ok | `linux_ci_full_rerun.log` / `verify_dir1_static_after.log` |
| 58 target / 552 例 | TARGETS 58、用例 552、0 FAILED | `unit_targets_census.tsv` |
| **源码 0 改动** | `src/**`+`test/**`+`tools/**`+`CMakeLists.txt` 共 **639** 文件 sha256 清单，终验前后 **diff=0** | [`source_manifest_before.txt`](_meta/evidence/source_manifest_before.txt) / [`source_manifest_after.txt`](_meta/evidence/source_manifest_after.txt) / [`source_manifest_diff.txt`](_meta/evidence/source_manifest_diff.txt)（0 行） |

> 说明：manifest 覆盖 `src/`、`test/`、`tools/` 下 `.h/.hpp/.cpp/.cc/.txt` 与仓库内 2 层内 `CMakeLists.txt`；
> 前后两份均在**终验批次内**生成（before=11:31:08，after=文档回填后），差集为空。

---

## 9. 文档回填

| 文件 | 改动 | sha256（前 12） |
|---|---|---|
| [`README.md`](../../../README.md) | 「4 个证据数字」改为 58 target / 552 例 / legacy 8·35，**明确历史口径不得混用**；Known issues #2 换 Windows 新数字、#4 改 legacy 覆盖面口径（format 已清零）；quick 描述与「继续读」补 51 报告入口 | `d4b814091156` |
| [`docs/整合/51_P2完成报告.md`](../../../docs/整合/51_P2完成报告.md) | **新增** P2 完成报告（批次总览/不变量/终验/Windows/残余/回滚） | `d90c0fbbc507` |
| [`docs/整合/49_代码可读性重构计划.md`](../../../docs/整合/49_代码可读性重构计划.md) | §0.0 P2 状态 ⬜→✅ + 新增 §0.0.2 P2 验收对照表（9 项） | `d025d8664ba5` |
| [`docs/代码阅读地图.md`](../../../docs/代码阅读地图.md) | 头部加「P2 复核」：主链锚点无变化（793/421），唯一路径变化 legacy 归位 `src/legacy/replication/` | `3e5dc9e159df` |
| [`docs/整合/00_总纲.md`](../../../docs/整合/00_总纲.md) | 补 51 链接 + 新增 P2 口径段；"P2 未开始"→ 已完成 | `0410d286e71e` |
| [`docs/README.md`](../../../docs/README.md) | 行号口径段补 51 链接（P2 结构清理 + 58/552 口径） | `63a349804853` |

- 文档回填后 `lint_docs` **PASS（94 文件）**；README 中的 58/552 与 legacy 8/35 与 §4.1/§5 一一对应。
- 历史文档（`docs/整合/11–31`、`docs/interview/`（已移入 `面试资料/10_归档/docs_interview_历史题库/`）等）保留写作时点快照，不逐字改写（与 P1 收口一致）。

---

## 10. 残余风险与后续建议（不强行变绿；区分既有/本轮引入）

| # | 项 | 性质 | 建议 |
|---|---|---|---|
| 1 | `wal_file_test` 未拆分（9 例中 8 例是生产 `WalFile` 测试） | P2-4 遗留（既有） | 拆出 1 个 legacy 用例到独立文件，让 `wal_file_test` 回默认档（≈0.25 人日） |
| 2 | legacy 35 例不在 ASan/TSan/UBSan/Valgrind/coverage 内（含上述 8 例生产 `WalFile` 用例） | P2-4 口径变化（既有，已登记） | 需要时在 full 增加 ON+sanitizer 的 legacy 分档 |
| 3 | 覆盖率分母变化（10,032→9,317）但 `COV_LINE_GATE=83.7` 未重估 | 本轮发现（口径） | 下阶段按新分母复核阈值；**本轮未下调门禁** |
| 4 | `ci.sh` coverage 阶段对 `build-cov/` 陈旧 `.gcda` 敏感（首跑红根因） | **本轮发现（环境/CI 健壮性，非源码）** | coverage 前清理/重建 `build-cov`，或把 `range` 加入 IGN 并显式提示；本轮**未改 CI** |
| 5 | Windows 非全平台等价：8 个 POSIX-only target 0 用例、1 个既有 PITR 平台边界失败、不跑 sanitizer/coverage/p4-p5 | 既有平台边界 | 维持"Windows=构建+可移植用例"的定位，不宣称全绿 |
| 6 | Windows `snapshot_state_test` 曾 1 次 TEMP rename `Permission denied` | 既有环境偶发（非本轮代码） | clean 复跑 10/10 通过；必要时在测试 harness 增加 rename 重试 |
| 7 | P2-1b（生命周期 `std::function`→`RaftHostPort`）、P2-2b（probe public + API re-baseline）、P2-3 S2 试点未做 | 计划内下批/可选（既有） | 按 49c 后续批次推进；P2-2b 需作者批准 |
| 8 | legacy 35 用例重写/退场（5–10 人日） | 计划内未做（既有） | 另立 Phase，与 `LogManager` 直连链路替换一起做 |
| 9 | `replicated_log_port.h` 仍在 `src/include/replication/`（层次倒挂仅 ON 构建存在） | P2-4 遗留（既有） | 随 legacy 退场删除/迁移 |
| 10 | P2-5a 独立批次报告/回滚目录缺失（交付物与 CI 阶段在库） | **文档完整性缺口（既有）** | 后续补登 `P2_5a` 报告或并入 51 §1 说明（本报告已如实登记） |

> 本轮**引入的失败=0**：唯一红阶段（首跑 coverage）为陈旧构建缓存，已最小处置并复跑全绿；Windows 唯一 red 为 P1 已登记既有平台边界。

---

## 11. 证据索引（本目录）

| 路径 | 内容 |
|---|---|
| `_meta/run_wsl_full_ci.sh` | 首跑全量 CI + 独立 legacy job（含环境快照 `evidence/wsl_env.txt`） |
| `_meta/run_coverage_rerun.sh` | 清理 17 个孤儿 `.gcda` 后按 ci.sh 口径重算覆盖率（不改门禁） |
| `_meta/run_wsl_full_ci_rerun.sh` | 清缓存全量复跑（终态 PASS） |
| `_meta/run_static_gates.sh` | 8 项静态门禁逐项复跑（`evidence/gates/`） |
| `_meta/run_windows_off_build.sh` | Windows 默认 OFF 构建 + 58 target 全量测试（`evidence/windows/`） |
| `_meta/evidence/linux_ci_full.log` / `.rc.txt` / `_summary.txt` | **首跑**（2998 s，coverage 红，根因见 §2.1） |
| `_meta/evidence/linux_ci_full_rerun.log` / `.rc.txt` / `_summary.txt` | **清缓存复跑**（585 s，RESULT PASS） |
| `_meta/evidence/wsl_ci_logs/`（318 份） / `wsl_ci_logs_rerun/`（323 份） | 两轮逐 target/阶段日志（含 asan/tsan/ubsan/cov/base/crash/legacy…） |
| `_meta/evidence/coverage_rerun/` | 孤儿 gcda 清单 + lcov 采集/提取/门禁日志 + `ci_cov*.info` |
| `_meta/evidence/unit_targets_census.tsv` | 58 target / 552 例逐 target 台账 |
| `_meta/evidence/gates/` | 8 项静态门禁终验日志 + `static_gates_rc_after.txt` |
| `_meta/evidence/linux_ci_quick_after_docs.log` / `_summary.txt` | **文档回填后** `ci.sh --quick` 复验（64 s，RESULT PASS） |
| `_meta/evidence/windows/` | 工具链 `env.txt`、build 日志、58 target `summary.tsv`/XML/逐 target 日志、key target 日志 |
| `_meta/evidence/source_manifest_*.txt` | 639 文件 sha256 前后清单 + 空 diff（零源码改动证据） |

---

## 12. 结论

**P2 收口完成。** 在**不改源码、不改门禁、不降阈值**的前提下，默认 OFF 构建全量 CI 达到终态 PASS：
58 target / 552 例（546 PASS + 6 SKIP + 0 FAIL）＋ legacy job 8/35 全绿；ASan/TSan/UBSan/Valgrind 0 报错；
coverage 84.7%/89.7% 门禁 PASS；静态门禁 8/8 PASS；61 兼容 API / disk 25 / wire / 28 崩溃点逐项不变；
Windows MinGW 默认 OFF 58/58 构建 + 501 例（唯一失败为既有 PITR 平台边界）。首跑 coverage 的陈旧缓存问题已定位并
以"删孤儿缓存 + 同口径重算 + 清缓存复跑"最小处置，未篡改任何标准；残余项均如实登记（§10）。
