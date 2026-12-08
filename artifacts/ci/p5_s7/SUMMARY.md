# P5-S7 全量验证 SUMMARY（Phase 5 收口 · 只构建/测试，未改源码）

> 依据：`docs/整合/22_Phase5实施计划.md` §8.5（D1–D11）/ §9 S7 / §9.1。
> 执行：子代理 `p5-s7-verify`，**2026-11-28 01:31–02:05（Asia/Shanghai）**。
> 边界：**未修改任何源码/测试/CMakeLists/ci.sh**（最终源码清单 SHA256 与开工时逐字相同，见 §7）；
> 未删除 `build/`（Windows `build/` 重新 configure 后保留，5.4 GB）；新增内容只有本目录 `artifacts/ci/p5_s7/**`。
> 证据根：`artifacts/ci/p5_s7/`（本文件为该目录索引）。

---

## 0. 结论（先看 10 条）

1. **Linux 全量 CI（14 阶段 / 46 target）PASS**：`RESULT: PASS`、exit 0、耗时 **1025 s（17m05s）**，2026-11-28 01:36:11 → 01:53:16 CST。46 个 target × 4 种构建（base/ASan/TSan/UBSan）各 **283/283** 用例全绿；Valgrind **0 error / 0 leak**；覆盖率 **83.7% 行 / 93.6% 函数**（门禁 ≥79%）。
2. **8 个 P5 新增 target × 3 轮全绿**：24 次运行 / **177 用例 0 失败 0 跳过**（每轮 59 例；总墙钟仅 14 s）。
3. **3 节点 SQL e2e PASS**：3 个真实 `bustub-replica --serve` 进程（31600/31610/31620）完成 选主 → CREATE/INSERT/SELECT → kill follower → 继续写 → **重启节点自动追平（node2 last_applied=4 ≥ max_commit=4）** → SELECT/healthz 200；另有 CI 内的 in-process 3 节点 SQL e2e gtest（`replica_sql_e2e_test`）全绿。
4. **运维脚本 PASS**：`verify_p4.sh` 10/10（含 kill -9 选主 311 ms）、`verify_p5.sh` 6/6（20 s soak，**234 ACKed / 78 rounds**，RSS 5.4 MB，threads 8）、`rebuild_sql_replica.sh` dry-run rc=0（fenced→启动→`/readyz`→清理，残留进程 0）。
5. **Windows reconfigure + 重建 PASS**：`build/` 以 **RelWithDebInfo + Ninja + MinGW g++ 13.2.0** 重新 configure（rc=0；`build/test/*.exe` 82 → 89：新增 7 个 test target，第 8 个 `log_recovery_test` 原已在 build.ninja；`build/` 保留未删）；`bustub-replica` + 46 test target 构建 **97/97 步、rc=0、0 error / 0 warning**（71 s），46/46 个 CI `test/<target>.exe` 全部产出；再跑 `ninja` 为 no-op。
6. **Windows 测试：44/46 target 绿，2 个 target / 4 个用例失败（S7 发现的新平台差异，见 §6）**：`replica_app_test` 2 例（Windows socket 双 bind 语义）、`s4_lifecycle_regression_test` 2 例（Windows Shutdown 约 3 s ≈ `kSocketTimeoutMs`，1 例为 3 ms 超限的墙钟 flake）。其余 248 用例中 **238 通过 / 6 跳过 / 4 失败**；旧 39 target 子集 **190 ran /186 passed / 0 failed / 4 skipped**，相对 T18 基线 181/177/0/4 只多 9 个**新增用例**（startup +5、raft_p0 +4），**无回归**。
7. **静态门禁补充检查 20/20 PASS**（只读）：65 条公有声明与 T16/S1 基线逐字一致；P0 冻结 6 文件、U3 disk 25 文件哈希不变；CMake 仅 2 处白名单变更（root/test CMake 未变）；wire 常量与帧头 5 处逐字存在；`main.cpp` 76 行 ≤120；15 个旧 CLI flag 全保留；`struct ReplicaConfig` 全仓唯一；`ci.sh` TARGETS = 46 = S1 的 38 + 8（0 删除 0 重复）；相对 T18 快照 **17 changed + 12 added、0 missing、0 白名单外漂移**。
8. **`/metrics` 指标名集合无漂移**：pre-S5 golden 二进制与当前 `build-linux/bin/bustub-replica` 各 **60 个指标名，逐名 identical**。
9. **S7 期间源码零漂移**：开工/收工两次源码清单（585 文件）SHA256 均为 `79452257…6f75d`；`build/`、`build-linux`、`build-asan/tsan/ubsan/cov` 均保留；收尾无残留进程/监听端口。
10. **不能据此签"Phase 5 完成"**：D9（Windows 新测试全绿）**未满足**（4 例失败，需 lead 决定改测试/加平台守卫/正式豁免）；D10（doc24 + 00/11 回填）与 D11（T09/T14 正式登记）**不在本次"只构建/测试"范围**；且 S1 计划中的 `scripts/phase5/verify_phase5.py`、S6 计划中的 `scripts/linux/verify_phase5.sh`、`docs/整合/24_Phase5完成报告.md` 在树内**不存在**（见 §8）。

---

## 1. 环境与源码同步（S7-1 前置）

| 项 | WSL2（Linux 侧） | Windows（宿主侧） |
|---|---|---|
| 系统 | Ubuntu，`Linux 6.18.40.1-microsoft-standard-WSL2` x86_64，16 vCPU / 15 GiB RAM | `MSYS_NT-10.0-26200`（Windows 10.0.26200），16 vCPU |
| 编译器 | g++ **15.2.0** | MinGW-w64 g++ **13.2.0**（`C:\mingw\mingw-w64-gcc-13.2-stable-r40`，CMakeCache 固定绝对路径） |
| 构建 | CMake **4.2.3** + Ninja **1.13.2** | CMake **3.31.6-msvc6**（VS2022 内置）+ Ninja **1.12.1** |
| 其它 | lcov **2.0-1**、valgrind **3.26.0**、curl | — |

**同步方式**：WSL 直接挂载 `C:\` 到 `/mnt/c`（`findmnt` = `C:\ /mnt/c 9p`），CI 直接在工作区
`/mnt/c/Users/Administrator/Desktop/bustub-master` 构建（`build-linux/CMakeCache.txt` 的
`CMAKE_HOME_DIRECTORY` 即该路径），**不存在第二份源码副本需要 rsync**。
- 585 个源码/脚本文件清单：Windows 侧 SHA256 `79452257538d876143e8d966e23cf57bd8f819f4137859dd4bdebf31fb69f75d`，
  WSL 侧逐字节相同（`source_manifest_windows.sha256` vs `source_manifest_wsl.sha256`，diff 为空）。
- WSL HOME 下存在 **stale 副本** `~/bustub`（`tools/bustub-replica/main.cpp` mtime 2026-11-27 10:29，Phase 5 前旧树）：
  **CI/验证全程未使用**，登记以免后续误用（`05_precheck.log` §0）。
- 显式 reconfigure：`cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo` → rc=0；
  `TARGETS` 解析 **46**；build all 46 targets → `ninja: no work to do`，`missing_test_binaries=0`
  （`05_precheck.log`，01:35:27）。

---

## 2. S7-1：Linux 全量 CI（`bash scripts/linux/ci.sh`，14 阶段）

命令（WSL）：`bash scripts/linux/ci.sh`（完整脚本 `10_full_ci.sh`；原始日志 `linux_full_ci.log`）

```
CI_EXIT_CODE=0
CI_START=2026-11-28 01:36:11 CST   CI_END=2026-11-28 01:53:16 CST
CI_ELAPSED_SECONDS=1025            RESULT: PASS
```

| # | 阶段 | 结果 | 关键数字 / 证据 |
|---|---|---|---|
| 1 | build (RelWithDebInfo) | **ok** | 46 target `ninja: no work to do`（S6 产物已是最新，S7 reconfigure 后确认） |
| 2 | unit tests | **ok** | 46 target，**283 用例全过**（`base_per_target.tsv`，0 fail/0 skip） |
| 3 | layer check | **ok** | `check_layers.sh` PASS |
| 4 | docs check | **ok** | `lint_docs.sh` PASS |
| 5 | format check | **ok** | `format_check.sh` PASS |
| 6 | online backup | **ok** | 在线快照备份 + 恢复闭环 ALL PASS（`wsl_tmp_logs/ci_backup.log`） |
| 7 | p4 deployment drills | **ok** | 10 项：坏配置拒绝/好配置接受/选主/20 条三副本提交/SIGTERM 退出 0/重启恢复 20 条/**kill -9 后 311 ms 选主**/滚动重启保 leader/恢复节点 log=35（`ci_p4.log`） |
| 8 | p5 fault injection + soak | **ok** | 20 s soak：**234 条 ACK / 78 轮**，3 副本全部 log≥234，drain 后 acked=235、min commit=239，**max RSS 5428 KB / max threads 8**（`ci_p5.log`） |
| 9 | stress (repeat + shuffle) | **ok** | `tcp_robustness_test`、`replication_protocol_test` 各 `--gtest_repeat=10 --gtest_shuffle` 全过（`ci_stress.log`） |
| 10 | **ASan** | **ok** | 46 target 全过；46 份日志中 **0 个 `ERROR: AddressSanitizer`、0 个 `ERROR: LeakSanitizer`**（`ASAN_OPTIONS=detect_leaks=1`）；build 89 步 |
| 11 | **TSan** | **ok (0 races)** | 46 target 全过；46 份日志中 **0 个 `WARNING: ThreadSanitizer`**（`TSAN_OPTIONS=halt_on_error=0`）；build 96 步 |
| 12 | **UBSan** | **ok** | 46 target 全过；46 份日志中 **0 个 `runtime error:`**（`-fno-sanitize-recover=all`）；build 96 步 |
| 13 | **Valgrind** | **ok** | `replication_protocol_test`：**`ERROR SUMMARY: 0 errors from 0 contexts`**，`All heap blocks were freed -- no leaks are possible`（`ci_valgrind.log`） |
| 14 | **coverage** | **ok** | `src/replication` 19 个源文件：**行 83.7%（4625/5527）、函数 93.6%（408/436）、分支 51.5%（3823/7425）**；D8 门禁 ≥79% → **PASS** |

补充：
- 每配置构建步数：ASan `89/89`、TSan `96/96`、UBSan `96/96`、coverage `96/96`；base 为 no-op。
- 单元/ASan/TSan/UBSan 的 **283 用例**构成（46 target）：见 `base_per_target.tsv`（逐 target 计数=Windows 对照用）。
- 覆盖率原始数据：`coverage_replication.info`（223 KB）、`coverage_full.info`（4.9 MB）、`coverage_summary.txt`；
  CI 日志内的汇总行与重捕获结果完全一致（lcov 2.0 的 14 条 `inconsistent` 警告为已知提示，不影响汇总）。
- 时间说明：CI 用时 1025 s，**超出** doc22 §8.6 预估 380–480 s（约 2.1–2.7×）。主要成本在 4 套 sanitizer/coverage
  构建（46 target 全量链接）+ 9p 文件系统；是否调整 quick/full 矩阵（§10.3 D4）需 lead 拍板（见 §8）。

---

## 3. S7-2：8 个 P5 新增 target × 3 轮（Linux build-linux）

命令：`bash artifacts/ci/p5_s7/30_tests3x.sh`；原始日志 `tests3x/r{1,2,3}_<target>.log`、汇总 `tests3x/summary.tsv`。

**总计：24 次运行（8 target × 3 轮）/ 177 用例 / 0 失败 / 0 跳过 / 0 非零退出；总墙钟 14 s。**

| target | 每轮用例 | ×3 轮结果 | 单次耗时 |
|---|---|---|---|
| `replica_config_test` | 18 | 18/18/18 PASS | <1 s |
| `replica_builder_test` | 17 | 17/17/17 PASS | <1 s |
| `replica_app_test` | 10 | 10/10/10 PASS | <1 s |
| `replica_embedded_test` | 3 | 3/3/3 PASS | 1 s |
| `replica_no_setter_after_start_test` | 2 | 2/2/2 PASS | <1 s |
| `replica_sql_e2e_test`（3 节点 SQL e2e gtest） | 1 | 1/1/1 PASS | 1 s |
| `log_recovery_test` | 1 | 1/1/1 PASS | <1 s |
| `s4_lifecycle_regression_test` | 7 | 7/7/7 PASS | 1–2 s |

对照：CI 的 unit-test 阶段对同 8 个 target 也各跑了 1 轮（全过，见 `wsl_tmp_logs/ci_base_*.log`），故 Linux 侧
8 个新 target 累计验证轮数 = **3（专项）+1（CI）**。

---

## 4. S7-3：3 节点 SQL e2e + 运维脚本

### 4.1 进程级 3 节点 SQL e2e（真实二进制 + 真实 loopback TCP）

脚本：`40_e2e_process.sh`；证据：`e2e_process/{e2e.log,sql.log,metrics_node{0,1,2}.txt,metric_names_node0.txt}`。

| 步骤 | 结果 |
|---|---|
| 构建工具 `bustub-replica` / `bustub-sql-client` | rc=0 |
| 起 3 个 `bustub-replica --serve`（raft 31600/31610/31620，metrics 31700/31701/31702） | 3/3 `/readyz` 200 |
| 选主 | leader_id=1 |
| `CREATE TABLE e2e(v int);` / `INSERT 42` / `SELECT` | 全 OK，SELECT 返回 42 |
| kill follower node2（SIGTERM） | 进程退出 |
| node2 宕机期间 `INSERT 43` / `SELECT` | OK，返回 43 |
| 用原数据目录重启 node2 | `/readyz` 200 |
| **追平校验（/metrics）** | **node2 `raft_last_applied=4` ≥ max(`raft_commit_index`)=4** |
| 重启后 `SELECT`（42/43）/ `INSERT 44` / `SELECT 44` | 全 OK |
| `/healthz` ×3 | 200/200/200 |
| `/metrics` 指标名 | 64 个指标行 / **60 个唯一名字**（与 pre-S5 二进制逐名一致，见 4.4） |
| 收尾 | 全节点 TERM 退出，残留 0；**`E2E_RESULT=PASS`** |

> 注：S6 计划中的 `scripts/linux/verify_phase5.sh` 在树内**不存在**，S6 实际交付的 e2e 是可进 CI 的
> gtest `replica_sql_e2e_test`（in-process 3 节点）。本次为满足 S7 "3 节点 SQL e2e" 验收，在
> **artifacts 目录**补了进程级脚本（不改 `scripts/`），两者均 PASS。

### 4.2 `verify_p4.sh`（BUILD_DIR=build-linux，BASE_PORT=23300）

rc=0，4 s，**10/10 PASS**：坏配置拒绝 → 好配置接受 → 选主 → 3 副本 20 条提交 → SIGTERM 退出 0 →
重启恢复 20 条 → leader=node0 → **kill -9 后 568 ms 选出新 leader** → 滚动重启全程保 leader →
备份恢复节点 log=34（`ops/verify_p4.log`）。

### 4.3 `verify_p5.sh`（BASE_PORT=24500，SOAK_SECONDS=20）

rc=0，20 s，**6/6 PASS**：20 s 内 3 节点持续写入 + 多轮 kill -9/重启（轮次 18/24/30/36/42/48/54/60/66/72），
**228 条 ACK / 76 轮**，3 副本日志全部 ≥228，drain 后 acked=229、**min commit=233**，
**max RSS 5444 KB，max threads 8**（`ops/verify_p5.log`；CI 内同一脚本另一轮为 234 ACK/78 轮，RSS 5428 KB）。

### 4.4 `rebuild_sql_replica.sh` dry-run 与 CLI 契约

- dry-run（`--node 1 --port 28191 --peers 28190,28191,28192 --metrics-port 28196 --data-root /tmp/... --force`）：
  rc=0，1 s：`[rebuild] old data -> …fenced.20261128-015632` → `started pid=…` → `[rebuild] ready` → 脚本清理该 pid；
  **leftover_processes=0**（`ops/rebuild_dryrun.log`）。
- CLI 契约：`--check-config` 好配置 **0**；`--port 0` **2**；`--id` 越界 **2**；`--version` **0**（`ops/cli_contract.log`）。
- **`/metrics` 名称集合**：pre-S5 golden 二进制（`%TEMP%\p5_s5_backup\pkg\p5_pre_s5_bin`，旧 main.cpp）
  与当前 `build-linux/bin/bustub-replica` 各 **60** 个指标名，`diff` 为空（`metrics_names/diff.txt`）。

---

## 5. S7-4：Windows 重新 configure + 构建 + 非 POSIX 测试

### 5.1 reconfigure（`build/`，RelWithDebInfo，未删除）

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo   → rc=0
CMAKE_BUILD_TYPE:STRING=RelWithDebInfo
CMAKE_CXX_COMPILER:UNINITIALIZED=C:\mingw\mingw-w64-gcc-13.2-stable-r40\bin\g++.exe
CMAKE_GENERATOR:INTERNAL=Ninja
build.ninja 重新生成于 2026-11-28 01:36:54（test exe target 82 → 89，新增 7 个；8 个 P5 新 CI target 全部可构建）
```
日志：`50_win_configure.log`。重新 configure 属 S7 明确要求（R-P5-07 / D9），`build/` **未删除**（5.4 GB 保留）。

### 5.2 构建 `bustub-replica` + 46 个 CI test target

命令：`51_win_build.sh`；日志 `51_win_build.log`、`51_win_build_summary.txt`。

| 指标 | 结果 |
|---|---|
| rc | **0** |
| 步数 | **97/97**（[97/97] Linking replica_app_test.exe） |
| 耗时 | **71 s**（-j16） |
| error 行 | **0** |
| warning 行 | **0** |
| 缺失产物 | **0**（46/46 `build/test/<target>.exe` + `build/bin/bustub-replica.exe`） |
| 复跑 | `ninja: no work to do`（二进制与当前树一一对应） |

### 5.3 非 POSIX 测试（46 个 exe 全跑，POSIX-only 用例编译掉/`GTEST_SKIP`）

命令：`55_win_run_tests.sh`；证据：`windows_tests/{summary.tsv,console.log,<target>.log,<target>.xml}`。

**总计：46/46 target 执行；248 用例 ran；238 passed；4 failed；6 skipped；2 个 target rc≠0；44/46 target 全绿。**

失败 4 例（均属 S4/S5 新增测试，**Windows 上首次运行**；T18 的旧 39 target 未覆盖它们）：

| # | target | 用例 | 现象 | 3 轮复跑 |
|---|---|---|---|---|
| F1 | `replica_app_test` | `StartFailureOnBoundPortRollsBackToFailed` | 阻塞者已 bind 同端口，`app->Start()` 仍返回 **true**（期望 false），State=READY 而非 FAILED | **3/3 稳定失败**（确定性） |
| F2 | `replica_app_test` | `HttpStartFailureRollsBackStartedServer` | 同上：HTTP 端口被占用后 Start 仍成功 | **3/3 稳定失败**（确定性） |
| F3 | `s4_lifecycle_regression_test` | `T12LifecycleIdempotentAndRestartRejected` | 首次 `Shutdown()` 耗时 **3007/3333/3366 ms**，断言 `<2000 ms` | **3/3 稳定失败**（确定性） |
| F4 | `s4_lifecycle_regression_test` | `Tlk06ShutdownFromWorkerThreadRejected` | 主线程收尾 `Shutdown()` **3003 ms**，断言 `<3000 ms` | 第 2/3 轮通过 → **1/3 偶发**（墙钟边界） |

根因判断（只读分析，**未改代码**）：
- F1/F2：`src/replication/tcp_transport.cpp` 对监听 socket 设置 `SO_REUSEADDR`；Linux 下第二次 bind 同端口会失败，
  而 Windows 的 `SO_REUSEADDR` 允许重复 bind → 测试预期的 "bind 失败" 在 Windows 不成立（平台语义差异，
  非生产回归；测试需改用 `SO_EXCLUSIVEADDRUSE`/端口占用替代手段或加 `_WIN32` 守卫）。
- F3/F4：`tcp_transport.cpp:133 constexpr int kSocketTimeoutMs = 3000;`（socket `SO_RCVTIMEO/SO_SNDTIMEO`）。
  Windows 上 `Shutdown()` join 处于阻塞 recv 的线程需等该 3000 ms 超时（Linux 上 close/shutdown 可立即唤醒），
  因此 Shutdown 约 3.0 s；两例失败都精确落在 3003–3007 ms。属 R-WIN-02 墙钟 flake 同族（平台行为差异）。

平台差异总账（同 46 target，Linux vs Windows）：

| 项 | Linux | Windows |
|---|---|---|
| 可执行用例数（ran） | **283** | **248**（35 例被 `#if !defined(_WIN32)` 编译掉） |
| 运行期 skip | 0 | **6**（`replication_concurrency_test`、`replication_protocol_test`、`wal_file_test`、`symmetric_raft_test` 各 1，`s4_lifecycle_regression_test` 2） |
| 失败 | 0 | 4（见上） |
| TSan | 有（0 race） | **无 TSan 运行时**（Windows 侧只跑功能/ASan 等价路径，平台差异） |
| in-process 3 节点 SQL e2e 耗时 | 1 s | **28 s**（Windows TCP/调度更慢，但 PASS） |

编译掉 35 例的分布：`multi_node 8 / replication_protocol 9 / crash_matrix 4 / append_batch 2 / auth 1 /
cluster_faults 1 / durability 2 / metrics 2 / partition 2 / prevote 2 / fault_rpc 1 / chunked_snapshot 1`
（逐 target 表：`platform_delta.tsv` / `platform_delta_summary.txt`）。

旧 39 target 对照 T18 基线：**190 ran / 186 passed / 0 failed / 4 skipped** vs T18 `181/177/0/4`；
差异仅 **+9 个新增用例**（`startup_test` +5 来自 S2 扩写、`raft_p0_regression_test` +4 来自 t17 测试层修改），
**0 回归**。

---

## 6. S7-5（补充）：静态只读门禁 20/20 PASS

脚本：`20_static_checks.py`；日志 `static_checks.log`；JSON `static_checks.json`。

| 组 | 检查 | 结果 |
|---|---|---|
| A | ReplicaServer 公有声明 65 条、逐字等于 T16/S1 基线、兼容 API 61 | PASS（65=65，61=61） |
| B | P0/T09/T14 冻结 6 文件哈希 == S1 基线（raft_node.h/.cpp、tcp_transport.h/.cpp、snapshot_service.h/.cpp） | PASS |
| C | U3 disk 格式 25 文件哈希 == S1 基线（WAL/SnapshotStore/SnapshotFile/HardState/SqlCommand/SQP5/SQL 状态机） | PASS |
| D | U6 CMake：仅 `src/bustub_replica/CMakeLists.txt`、`tools/bustub-replica/CMakeLists.txt` 变化；root/test CMake 未变 | PASS |
| E | wire：`kMagic=0x314C5242`、wire `kProtocolVersion=3`、`PutU32/PutU8/帧头校验` 5 处逐字；`kReplicationVersion="0.4.0"`、`version.h kProtocolVersion=4` | PASS |
| F | `main.cpp` = **76 行**（≤120）；S5 前 15 个 CLI flag 全保留 | PASS |
| G | 全仓 `struct ReplicaConfig` 仅 1 处（`src/include/replication/config.h`） | PASS |
| H | `ci.sh` TARGETS = **46**，无重复，= S1 的 38 + 8（0 删除） | PASS |
| I | 相对 T18 快照：17 changed + 12 added + 0 missing，全部在 Phase5/P0 白名单内（U8 diff 审查） | PASS |

变更集（相对 T18 快照，白名单内）：
- **changed(17)**：raft_node.h/.cpp、tcp_transport.h/.cpp、snapshot_service.h/.cpp（P0）；
  config.h/.cpp、startup.h/.cpp、startup_test.cpp（S2）；main.cpp、CMakeLists×2（S3/S5）；
  `in_memory_raft_transport.h`、`multi_node_test.cpp`、`raft_p0_regression_test.cpp`（t17/P0 测试层）。
- **added(12)**：`src/include/bustub_replica/replica_{app,builder}.h`、`src/bustub_replica/replica_{app,builder}.cpp`、
  `tools/bustub-replica/options.{h,cpp}`、`test/replica/replica_{config,builder,app,embedded,no_setter_after_start,sql_e2e}_test.cpp`。
- **missing(0)**。

最终树哈希：`after.sha256`（含 585 文件清单的 SHA256、24 个受保护/新增关键文件哈希）。
`source_manifest_final.sha256` 与开工时 `source_manifest_wsl.sha256` **逐字相同**
（`79452257538d876143e8d966e23cf57bd8f819f4137859dd4bdebf31fb69f75d`）。

---

## 7. S7 期间"不改源码 / 不删 build"核对

| 承诺 | 结果 | 证据 |
|---|---|---|
| 未改源码/测试/CMake/ci.sh | **PASS**：开工/收工源码清单（585 文件）SHA256 完全一致，`SOURCE_DRIFT_DURING_S7=NONE` | `final_check.log` §1、§2 |
| 未删除 `build/` | **PASS**：`build`（5.4 GB、89 个 test exe、13 个 bin 工具）、`build-linux/asan/tsan/ubsan/cov` 均存在 | `final_check.log` §3 |
| 新增仅限证据目录 | `artifacts/ci/p5_s7/**`（脚本/日志/TSV/XML/metrics 采样） | 本目录 |
| 无残留进程/端口 | 收尾 `pgrep`/`ss` 为空 | `final_check.log` §4 |
| `build/` 被 reconfigure（允许且要求） | `build.ninja` 于 01:36:54 重新生成；CMakeCache=RelWithDebInfo/Ninja/g++13.2 | `50_win_configure.log` |

---

## 8. 残余风险 / 未完成项 / 待 lead 决策

### 8.1 阻断"Phase 5 完成"的项

1. **D9 Windows 未达标**：4 个新测试用例在 Windows 稳定/偶发失败（§5.3）。
   需 lead 决定：(a) 修测试平台可移植性（F1/F2 用独占 bind 或 `_WIN32` 守卫；F3/F4 放宽 Windows 墙钟阈值或加 POSIX 守卫）；
   (b) 正式登记为平台差异并豁免；(c) 修生产代码让 Windows Shutdown 立即唤醒（超出 S7 范围）。
   **本次未改任何源码/测试**（按要求失败修复需先报告）。
2. **D10 文档未回填**：`docs/整合/24_Phase5完成报告.md` 不存在，`00_总纲`/`11` 未回填（S7 计划要求；本任务边界为"只构建/测试+SUMMARY"，故未写文档）。
3. **D11 前置登记未复核**：P0 冻结哈希已有证据（B1 PASS），但 doc17 §6.7 的 T14 完成/豁免双登记无法由构建/测试证明，需文档层确认。

### 8.2 计划交付物缺失登记（树内不存在，非本次可改）

| 计划交付 | 现状 |
|---|---|
| `scripts/phase5/verify_phase5.py`（S1） | **不存在**；本次以 `artifacts/ci/p5_s7/20_static_checks.py` 做等价只读检查（20/20 PASS），但它不在正式门禁位置 |
| `scripts/linux/verify_phase5.sh`（S6 的 e2e 脚本） | **不存在**；S6 交付为 gtest `replica_sql_e2e_test`；本次补充的进程级 e2e 在 `artifacts/ci/p5_s7/40_e2e_process.sh`（非仓库脚本） |
| `artifacts/ci/p5_s2/s3/s4/s6_*` 证据目录 | **不存在**（仅 S1 基线、S5 验收有目录）；S2–S6 的证据链需补登记 |
| doc24 / 00 / 11 回填 | **不存在**（见 8.1-2） |

### 8.3 其它残余风险

- **CI 时长 1025 s** 远超 doc22 §8.6 预算 380–480 s（约 2.1–2.7×），若维持 46 target × 4 sanitizer 构建，
  建议按 D4 调整矩阵（例如 embedded/e2e 只进 full，或 sanitizer 只跑变化模块）。
- **Valgrind 覆盖面**：ci.sh 只对 `replication_protocol_test` 做 memcheck（设计如此），并非全 46 target 的泄漏检查。
- **Windows 无 TSan**：平台差异，Phase 5 的锁序/线程契约仍只有 Linux TSan 证据。
- **Windows 墙钟类断言**：除本次 4 例外，T18 已登记 `LogReplicationTest.TcpAsyncBatchingBeatsSync` 软墙钟 flake（R-WIN-02），
  本次 Windows 单轮运行未复现（0 fail in that target），但风险仍在。
- **覆盖率 gate 只看行覆盖**（83.7%）；分支覆盖 51.5% 未设门禁，新代码分支质量未被门禁覆盖。
- **9p 文件系统 + stale `~/bustub`**：WSL 构建直接跑在 `/mnt/c`（慢但无副本漂移）；后续如切到 WSL 原生盘需重新做全量基线。
- **`kReplicationVersion` 仍为 `0.4.0`**（D5 决策项未拍板）；wire 常量未动。

---

## 9. 证据文件索引（`artifacts/ci/p5_s7/`）

| 文件 | 内容 |
|---|---|
| `SUMMARY.md` | 本文件 |
| `05_precheck.sh` / `05_precheck.log` / `05_build.log` | WSL 环境、源码同步、reconfigure、46 target build 预检 |
| `10_full_ci.sh` / `linux_full_ci.log` | Linux 全量 CI（14 阶段）原始输出 + exit/耗时 |
| `wsl_tmp_logs/` (195 文件) | CI 各阶段原始日志：`ci_base_*` / `ci_asan_*` / `ci_tsan_*` / `ci_ubsan_*` 各 46 份；`ci_build_*` 5 份；`ci_p4/p5/backup/stress/valgrind` |
| `base_per_target.tsv` / `asan_per_target.tsv` / `tsan_per_target.tsv` / `ubsan_per_target.tsv` | 逐 target 用例计数（46×4） |
| `coverage_summary.txt` / `coverage_replication.info` / `coverage_full.info` | 覆盖率汇总与原始数据（19 文件，行 83.7% / 函数 93.6% / 分支 51.5%） |
| `30_tests3x.sh` / `tests3x/` | 8 个新 target ×3 轮（summary.tsv、逐次日志、totals.txt、failures_detail.txt） |
| `40_e2e_process.sh` / `e2e_process/` | 进程级 3 节点 SQL e2e（3 进程、kill/restart、metrics 追平校验、healthz） |
| `41_ops.sh` / `ops/` | verify_p4 / verify_p5 / rebuild dry-run / CLI 契约 / tools_build |
| `42_metrics_names.sh` / `metrics_names/` | pre-S5 vs 当前 `/metrics` 名称集合（60/60 identical） |
| `20_static_checks.py` / `static_checks.log` / `static_checks.json` | 静态只读门禁 20/20 + 相对 T18 的 17 changed / 12 added / 0 missing |
| `50_win_configure.log` / `51_win_build.sh` / `51_win_build.log` / `51_win_build_summary.txt` | Windows reconfigure 与 97/97 步构建（0 error/0 warning） |
| `55_win_run_tests.sh` / `windows_tests/` | Windows 46 target 测试（summary.tsv、逐 target log/xml、failures_detail、skips_detail） |
| `56_win_fail_rerun.sh` / `windows_tests_rerun/` | 4 个失败用例的 ×2 复跑（1 例 flake、3 例确定性） |
| `61_platform_delta.sh` / `platform_delta.tsv` / `platform_delta_summary.txt` | Linux 283 vs Windows 248 用例差（35 编译掉）逐 target |
| `60_summarize_ci.sh` | CI 分配置汇总脚本 |
| `70_final_check.sh` / `final_check.log` | 收工零漂移/构建目录/残留进程检查 |
| `source_manifest_wsl.sha256` / `source_manifest_windows.sha256` / `source_manifest_final.sha256` / `after.sha256` | 585 文件源码清单（WSL/Windows 逐字节一致）与最终关键文件哈希 |

## 10. 复现命令（最短路径）

```bash
# Linux（WSL，工作区 /mnt/c/...）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
bash scripts/linux/ci.sh                                   # 14 阶段，46 target（~17 min）
bash artifacts/ci/p5_s7/30_tests3x.sh                      # 8 新 target ×3 轮
bash artifacts/ci/p5_s7/40_e2e_process.sh                  # 进程级 3 节点 SQL e2e
bash artifacts/ci/p5_s7/41_ops.sh                          # verify_p4/p5 + rebuild dry-run
python3 artifacts/ci/p5_s7/20_static_checks.py .           # 静态只读门禁

# Windows（Git Bash，PATH 需含 VS 自带 Ninja）
CMAKE='.../CMake/bin/cmake.exe'; export PATH='.../CMake/Ninja':$PATH
"$CMAKE" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
bash artifacts/ci/p5_s7/51_win_build.sh                    # bustub-replica + 46 target
bash artifacts/ci/p5_s7/55_win_run_tests.sh                # 非 POSIX 测试（46 exe）
bash artifacts/ci/p5_s7/56_win_fail_rerun.sh               # 失败项复跑分类
```
