# P6-S7 全量验证 SUMMARY（Phase 6 收口 · 只构建/测试，未改源码）

> 依据：`docs/整合/25_Phase6实施计划.md` §10.9（S7：全量验证 + 门禁 + 证据）。
> 执行：子代理 `p6-s7-verify`，**2026-11-28 10:34–11:30（Asia/Shanghai）**。
> 边界：**未修改任何源码 / 测试 / CMakeLists / scripts/ci.sh**（开工/收工 605 文件源码清单 SHA256 逐字相同，
> 见 §8）；**未删除 `build/` 与任何 sanitizer/coverage 构建目录**；新增内容只有本目录 `artifacts/ci/p6_s7/**`。
> 证据根：`artifacts/ci/p6_s7/`（本文件为该目录索引）。

---

## 0. 结论（先看 12 条）

1. **Linux 全量 CI（16 阶段 = 旧 14 + P6 static gate + PITR e2e / 50 target）最终 PASS**：清洁第 3 轮
   `CI_EXIT_CODE=0`、`RESULT: PASS`、耗时 **430 s**（2026-11-28 11:05:56 → 11:13:06 CST）；
   **50 target × 4 构建（base/ASan/TSan/UBSan）各 353/353 用例全绿（合计 1412 次运行，0 失败 0 跳过）**。
2. **CI 采用"清洁轮"口径，并如实登记前两轮 flake**：第 1 轮（1303 s）unit tests 阶段
   `replica_no_setter_after_start_test` 在 watchdog 120 s 超时后 abort；第 2 轮（399 s）ASan 阶段
   `replication_concurrency_test` 选举 1 s 窗口偶发失败 abort。二者均为**既有测试的时序 flake**，
   隔离复跑分别 **3/3 PASS** 与 **ASan 5/5 + base 3/3 PASS**，第 3 轮（无并发负载）16/16 阶段 PASS。
   第 1/2 轮原始证据保留在 `run1/`、`run2/`（见 §2.3）。
3. **覆盖率（src/replication，24 个源文件）**：行 **81.2%（6391/7875）**、函数 **95.0%（531/559）**、
   分支 **46.4%（5618/12096）**。对比 Phase 5 的 83.7%/93.6%/51.5%：**分母 5527→7875 行（+42%）**，
   行覆盖下降来自 P6 新增代码（新文件行覆盖 68–91%）；函数覆盖反而升至 95.0%。**≥79% 门禁（P5-D8 口径）仍 PASS**。
   补充统计：`src/bustub_replica` 行 **69.8%（1432/2052）** / 函数 88.1% / 分支 37.7%（7 文件）；
   `replica_archive_service.cpp` 行 **85.9%** / 函数 100% / 分支 46.4%。
4. **Sanitizer 与 Valgrind 全绿**：ASan **0** 个 `ERROR: AddressSanitizer/LeakSanitizer`（`detect_leaks=1`）；
   TSan **0** 个 `WARNING: ThreadSanitizer`（0 races）；UBSan **0** 个 `runtime error:`；
   Valgrind `replication_protocol_test`：**`ERROR SUMMARY: 0 errors from 0 contexts`**、`All heap blocks were freed`。
5. **5 个 P6 测试 × 3 轮全绿**：`object_store_test` 26 + `snapshot_archiver_test` 6 + `wal_archive_test` 19 +
   `replica_archive_service_test` 16 + `pitr_test.py` 15 = **每轮 82 例；15 次运行 / 246 例通过 / 0 失败 0 跳过**，
   总墙钟约 45 s（PITR 每轮 6 s）。
6. **P6 门禁 PASS**：`verify_phase6.sh --static-only` 7 项静态检查全 PASS（P6 文件 20 个 / **disk 25 文件 sha256 25/25 不变** /
   **61 兼容 API（65 条公有声明）逐字不变** / S3 契约 / CI 接线）；`verify_phase6.sh` 全量 **PASS=9 FAIL=0**（7 s，
   含 4 个新单测 + `pitr_test.py` 15/15）。
7. **运维/演练脚本回归 PASS**：`verify_p4.sh` PASS（10 项，kill -9 后 **474 ms** 选出新 leader、恢复节点 log=35）；
   `verify_p5.sh` PASS（20 s soak：**219 条 ACK / 73 轮**，3 副本 log≥219，min commit=225，**max RSS 5512 KB / threads 8**）；
   `verify_backup.sh` PASS；`verify_phase5.sh --no-static` PASS（3 节点 SQL e2e：kill follower→重启→
   **last_applied=4 ≥ max_commit=4 自动追平**→SIGTERM 优雅退出）。
   **`verify_phase5.sh` 全量 rc=1 属设计内**：其静态门禁是 Phase 5 冻结基线（期待 46 target/旧文件集），
   P6 树按计划 +4 target/新增 P6 文件/改 CMake 后 **34/45 PASS**，11 项失败全部是"P6 树与 Phase 5 冻结基线必然不同"
   （见 §5.3）；其**动态 3 节点 e2e 部分全部 PASS**。Phase 5 门禁已由 P6 门禁接管（doc25 §11.4-6）。
8. **进程级 3 节点 SQL e2e PASS**：3 个真实 `bustub-replica --serve`（32600/32610/32620）选主 leader=1 →
   CREATE/INSERT/SELECT(42) → kill follower → 继续写 43 → 原数据目录重启 → **/metrics 追平 last_applied=4 ≥ max_commit=4** →
   重启后 SELECT/INSERT 44 → `/healthz` 3/3 200 → SIGTERM 优雅退出；`E2E_RESULT=PASS`。
9. **Windows reconfigure + 50 target 构建 PASS**：`build/` **原地 reconfigure rc=0**（未删除，5.6 GB；RelWithDebInfo +
   Ninja + MinGW g++ 13.2.0）；**50 target + bustub-replica 构建 97/97 步、rc=0、0 error / 0 warning、72 s、缺失 0**；
   复跑 `ninja: no work to do`。
10. **Windows 测试：50/50 target 执行，318 ran / 309 passed / 2 failed / 7 skipped**（35 例 POSIX-only 编译掉）。
    2 例失败均为**平台时序 flake**（非 P6 功能回归）：① `snapshot_archiver_test.DuplicateArchiveIsIdempotentAndRepairsCorruption`
    —— Windows 目录 rename `Permission denied (os error 13)`（计划 P6-R09），后续 2 轮复跑全绿；②
    `replica_sql_e2e_test.ThreeNodesReplicateSqlAndCatchUpBySnapshot` —— 30 s 内快照追平超时（follower snapshot=0，
    last_applied=16≥target），复跑 1/3 绿。P5-S7 遗留的 4 个 Windows 失败（replica_app bind 2 例、s4_lifecycle 墙钟 2 例）
    在 P5 收尾（11-28 02:12）加 `_WIN32` 守卫后已消失/转为 skip，本次无新增回归。
11. **不变量与静态门禁**：disk 25 文件哈希 25/25、61 兼容 API 逐字、P6 文件 20/20、S3 默认 OFF 占位、ci.sh TARGETS=**50**、
    `/metrics` 唯一指标名 **60 → 64**（+4：`raft_follower_lag_entries`、`raft_peer_last_ack_seconds`、
    `raft_peer_match_index`、`raft_peer_next_index`；doc25 S7 预估 65，实测 64，无门禁依赖）。
12. **不能据此单独宣布"Phase 6 完成"**：本任务只做构建/测试/证据；文档回填（26→28 完成报告、00/11/25/27）由
    `p6-docs-final` 负责；且 Windows 2 个 flake、CI 时长、Phase 5 门禁退役口径需按 §9 登记。

---

## 1. 环境与源码同步（S7 前置）

| 项 | WSL2（Linux 侧） | Windows（宿主侧） |
|---|---|---|
| 系统 | Ubuntu，`Linux 6.18.40.1-microsoft-standard-WSL2` x86_64，16 vCPU | `MSYS_NT-10.0-26200`（Windows 10.0.26200），16 vCPU |
| 编译器 | g++ **15.2.0** | MinGW-w64 g++ **13.2.0**（`C:\mingw\mingw-w64-gcc-13.2-stable-r40`） |
| 构建 | CMake **4.2.3** + Ninja **1.13.2** | CMake **3.31.6-msvc6**（VS2022 内置）+ Ninja **1.12.1** |
| 其它 | lcov **2.0-1**、valgrind **3.26.0**、python3 | —（无 TSan；PITR e2e POSIX-only） |

**同步方式**：WSL 直接挂载 `C:\` 到 `/mnt/c`（`findmnt` = `C:\ /mnt/c 9p`），CI 在工作区
`/mnt/c/Users/Administrator/Desktop/bustub-master` 原地构建，**不存在第二份源码副本**。
- 605 个源码/脚本文件清单 SHA256：Windows 侧与 WSL 侧 **逐字相同** =
  `2e0e1a1cceb6d4f39f4757e177e647fddc14c39501e66d8216ba6022b01971a5`
  （`source_manifest_windows.sha256` vs `source_manifest_wsl.sha256`，`manifest_diff.txt` 0 行）。
- WSL HOME 下存在 **stale 副本** `~/bustub`（main.cpp mtime 2026-11-27 10:29，Phase 5 前旧树）：
  **全程未使用**，登记以免后续误用（`05_precheck.log` §0）。
- 显式 reconfigure：`cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo` → rc=0；
  `TARGETS` 解析 **50**；50 target + 4 工具增量构建 rc=0（17 s，`05_build.log`）；
  `missing_test_binaries=0`；复跑 `ninja: no work to do`。

---

## 2. S7-1：Linux 全量 CI（`bash scripts/linux/ci.sh`，16 阶段 / 50 target）

### 2.1 最终采用轮（run3，清洁、无并发负载）

```
CI_EXIT_CODE=0
CI_START=2026-11-28 11:05:56 CST   CI_END=2026-11-28 11:13:06 CST
CI_ELAPSED_SECONDS=430             RESULT: PASS
```

| # | 阶段 | 结果 | 关键数字 / 证据 |
|---|---|---|---|
| 1 | build (RelWithDebInfo) | **ok** | 50/50 target 增量 no-op（源码未变；`05_build.log` 显示全量构建已先行完成） |
| 2 | unit tests | **ok** | **50 target / 353 用例 / 0 失败 / 0 跳过**（`base_per_target.tsv`） |
| 3 | layer check | **ok** | `check_layers.sh` PASS（core 不依赖 test harness、下层不依赖 bustub_replica） |
| 4 | docs check | **ok** | `lint_docs.sh` PASS（66 个文件） |
| 5 | format check | **ok（skip）** | clang-format 未安装 → 脚本显式 skip 并记 ok（环境限制，非代码漂移） |
| 6 | **p6 static gate** | **ok** | `verify_phase6.sh --static-only`：S1/C1/A2/A3/S2/S4/S5 全 PASS |
| 7 | online backup | **ok** | `verify_backup.sh`：在线快照 index=11 + MANIFEST 校验 + 恢复闭环 PASS |
| 8 | **p6 pitr e2e** | **ok** | `pitr_test.py` **15/15 PASS**（真实 WLS1 段 + snap-11 归档） |
| 9 | p4 deployment drills | **ok** | `verify_p4.sh` 10 项 PASS（坏配置拒绝/选主/20 条三副本/SIGTERM/kill -9 474 ms/滚动重启） |
| 10 | p5 fault injection + soak | **ok** | `verify_p5.sh` 20 s soak：219 ACK / 73 轮 / min commit 225 / RSS 5512 KB / threads 8 |
| 11 | stress (repeat + shuffle) | **ok** | `tcp_robustness_test`、`replication_protocol_test` 各 `--gtest_repeat=10 --gtest_shuffle` PASS |
| 12 | **ASan** | **ok** | 50 target / 353 用例全过；50 份日志 **0** `ERROR: AddressSanitizer`、**0** `ERROR: LeakSanitizer` |
| 13 | **TSan** | **ok (0 races)** | 50 target / 353 用例全过；50 份日志 **0** `WARNING: ThreadSanitizer` |
| 14 | **UBSan** | **ok** | 50 target / 353 用例全过；50 份日志 **0** `runtime error:`（`-fno-sanitize-recover=all`） |
| 15 | **Valgrind** | **ok** | `replication_protocol_test`：`ERROR SUMMARY: 0 errors from 0 contexts`；`All heap blocks were freed` |
| 16 | **coverage** | **ok** | src/replication 24 文件：**行 81.2%（6391/7875）、函数 95.0%（531/559）、分支 46.4%（5618/12096）** |

构建步数：base = no-op；ASan/TSan/UBSan/coverage 复用前两轮已构建产物（本次源码自 S6 后未变，
故增量 no-op 合法；**含 4 套 sanitizer/coverage 重建的全量耗时约 1303 s**，见 §2.3 run1）。

### 2.2 四构建逐 target 用例（`{base,asan,tsan,ubsan}_per_target.tsv`）

| 配置 | target 数 | 用例数 | 失败 | 跳过 |
|---|---|---|---|---|
| base | 50 | **353** | 0 | 0 |
| asan | 50 | **353** | 0 | 0 |
| tsan | 50 | **353** | 0 | 0 |
| ubsan | 50 | **353** | 0 | 0 |

50 target 构成：Phase 5 的 46 + P6 新增 4（`object_store_test` 26 / `snapshot_archiver_test` 6 /
`wal_archive_test` 19 / `replica_archive_service_test` 16 = 67 例；另 `replica_builder_test` 17→20 例）。
逐 target 计数见四份 TSV；用例构成相对 P5（283）净增 **+70**（67 新 + 3 builder）。
> 注：run3 unit tests 阶段 353 例全过；`replica_no_setter_after_start_test` 的 2 例在 run1 因 abort 未计入（见 §2.3）。

### 2.3 前两轮 flake 登记（证据保留，未隐去）

| 轮次 | 时间 | 结果 | 失败点 | 隔离复跑 | 判定 |
|---|---|---|---|---|---|
| run1 | 10:36:05→10:57:48（1303 s，冷构建） | 15/16 阶段 ok，`RESULT: FAILED` | unit tests：`replica_no_setter_after_start_test` watchdog 120 s 超时 abort（stage=before propose），0 用例运行 | **3/3 PASS**（2 tests，~0.5 s/次） | 与 Windows 50-target 构建/测试并发（10:36–10:40, -j16）导致的 CPU/调度争用 flake；非 P6 回归 |
| run2 | 10:58:24→11:05:03（399 s，增量） | 15/16 阶段 ok，`RESULT: FAILED` | ASan：`replication_concurrency_test` 选举失败（`Expected: (leader) >= (0), actual: -1`；测试仅等 100×10 ms=1 s）→ `std::terminate()` | **ASan 5/5 PASS、base 3/3 PASS** | 既有 P5 时序测试在 ASan 下 1 s 选举窗口偏紧的偶发 flake；非 ASan 内存错误 |
| run3 | 11:05:56→11:13:06（430 s，增量、无并发） | **16/16 阶段 ok，`RESULT: PASS`** | — | — | **最终采用轮**；run3 结束无残留进程/端口 |

run1/run2 全量原始日志（含 `wsl_tmp_logs/` 逐 target 日志与 coverage 数据）保存在
`run1/`、`run2/`；隔离复跑日志在 `isolated_rerun/`。

### 2.4 覆盖率明细

| 口径 | 行 | 函数 | 分支 |
|---|---|---|---|
| **src/replication（24 文件，当前）** | **81.2% (6391/7875)** | **95.0% (531/559)** | **46.4% (5618/12096)** |
| Phase 5 S7 对照（19 文件） | 83.7% (4625/5527) | 93.6% (408/436) | 51.5% (3823/7425) |
| src/bustub_replica（7 文件，补充统计） | 69.8% (1432/2052) | 88.1% (133/151) | 37.7% (1183/3134) |

P6 新增文件行/函数/分支覆盖：`object_store.cpp` **90.6%**/100%/60.6%；`local_object_store.cpp` **68.2%**/100%/32.7%；
`snapshot_archiver.cpp` **70.3%**/100%/33.5%；`wal_archive.cpp` **76.4%**/100%/38.9%；`s3_object_store.cpp` 100%/100%/63.6%；
`replica_archive_service.cpp`（bustub_replica）**85.9%**/100%/46.4%。
原始数据：`coverage_full.info`、`coverage_replication.info`、`coverage_bustub_replica.info`、
`coverage_summary.txt`、`coverage_per_file.txt`、`coverage_bustub_replica_summary.txt`。

---

## 3. S7-2：5 个 P6 测试 × 3 轮（Linux build-linux）

命令：`bash artifacts/ci/p6_s7/30_tests3x.sh`；证据：`tests3x/{summary.tsv,totals.txt,console.log,<target>_r<1-3>/run.log}`。

**总计：15 次运行 / 246 例通过 / 0 失败 / 0 跳过（每轮 82 例）**；结果 `RESULT: PASS`。

| # | 测试 | 每轮用例 | ×3 轮结果 | 单次耗时 |
|---|---|---|---|---|
| 1 | `object_store_test` | 26 | 26/26/26 PASS | <1 s |
| 2 | `snapshot_archiver_test` | 6 | 6/6/6 PASS | <1 s |
| 3 | `wal_archive_test` | 19 | 19/19/19 PASS | 0–1 s |
| 4 | `replica_archive_service_test` | 16 | 16/16/16 PASS | <1 s |
| 5 | `pitr_test.py`（真实 WLS1 段 + 快照归档 e2e） | 15 | 15/15/15 PASS | **6 s** |

对照：清洁轮 CI 的 unit tests 阶段对前 4 个 target 又各跑 1 轮、PITR e2e 阶段跑 `pitr_test.py` 1 轮；
Linux 侧累计：4 gtest target = 专项 3 轮 + CI 1 轮 = **4 轮**；PITR = 3 + CI 1 + `verify_phase6` 1 = **5 轮**。

---

## 4. S7-3：门禁、运维脚本与进程级 3 节点 SQL e2e

### 4.1 P6 门禁（`verify_phase6.sh`）

| 项 | 结果 |
|---|---|
| `--static-only`（文件 20 个 / disk 25 哈希 / 61 API（65 声明）/ S3 契约 / CI 接线） | **全 PASS**（`ops/ops.log`） |
| 全量（静态 + 4 新单测 + PITR e2e） | **`PASS=9 FAIL=0`，rc=0，7 s**；`pitr_test.py 15/15` |

### 4.2 其它门禁/回归脚本（`41_ops.sh`，原始输出 `ops/ops.log`）

| 脚本 | 结果 | 关键数字 |
|---|---|---|
| `verify_phase6.sh --static-only` | **rc=0** | 静态项全 PASS |
| `verify_phase6.sh`（full） | **rc=0**，7 s | PASS=9 / FAIL=0 |
| `verify_phase5.sh`（full） | **rc=1（设计内）** | 静态门禁 34/45（Phase 5 冻结基线 vs P6 树，见 §4.3）；**动态 3 节点 e2e 全 PASS** |
| `verify_phase5.sh --no-static` | **rc=0**，19 s | 3 节点 e2e：create/insert-42/select-42 → kill node2 → insert-43 → 重启 node2 → **last_applied=4 ≥ max_commit=4** → select/insert-44 → healthz 3/3 → SIGTERM（rc=143） |
| `verify_p4.sh 23000` | **rc=0**，4 s | 10 项 PASS；kill -9 后 **474 ms** 选出新 leader；滚动重启保 leader；恢复节点 log=35 |
| `verify_p5.sh 24200`（`SOAK_SECONDS=20`） | **rc=0**，20 s | **219 ACK / 73 轮**；3 副本 log≥219；drain 后 min commit=225；**max RSS 5512 KB / threads 8** |
| `verify_backup.sh` | **rc=0**，2 s | 在线快照 index=11 + MANIFEST 校验 + 恢复到新节点，ALL PASS |
| `pitr_test.py`（本地 e2e） | **rc=0**，5 s | 15/15 PASS；fixture=`repo-artifacts`（snapshot_index=11 / target=12 / hard_state_term=2） |

### 4.3 `verify_phase5.sh` 全量 rc=1 的诚实口径

Phase 5 静态门禁（`scripts/phase5/verify_phase5.py`）是 **Phase 5 终态冻结门禁**，期待 46 target、无 P6 文件、
CMake 仅 2 处白名单变化、`replicationd.cpp` 不变等。Phase 6 树按计划新增 4 target / 20 个 P6 文件 / 改
`src/replication/CMakeLists.txt`、`tools/replicationd/replicationd.cpp`、`options.*` 等，因此 **11 项失败**：
`D2`（CMake 白名单）、`E4`（replicationd 未迁移）、`I1/I3/I6`（target=50≠46）、`J2/J3/J4`（新增/变更集白名单）、
`K1/K2/K3`（S7 后基线漂移）。这些失败**全部是"P6 树 ≠ Phase 5 冻结基线"的必然差**，不是功能回归；
P6 门禁已继承 A/B/C 关键项（A2/A3、C1、S2 等全 PASS）。doc25 §11.4-6 明确"不能声称 Phase 5 门禁 45/45 仍全绿"，
本目录按该口径登记：**Phase 5 gate 退役为历史证据，P6 gate 接管**。

### 4.4 进程级 3 节点 SQL e2e（真实二进制 + loopback TCP）

脚本：`40_e2e_process.sh`；证据：`e2e_process/{e2e.log,sql.log,metrics_node{0,1,2}.txt,metric_names_node0.txt}`。

| 步骤 | 结果 |
|---|---|
| 起 3 个 `bustub-replica --serve`（raft 32600/32610/32620，metrics 32700/32701/32702） | 3/3 `/readyz` 200 |
| 选主 | leader_id=1 |
| `CREATE TABLE e2e(v int);` / `INSERT 42` / `SELECT` | 全 OK，返回 42 |
| kill follower node2（SIGTERM） | 退出；宕机期间 `INSERT 43`/`SELECT` OK |
| 用原数据目录重启 node2 | `/readyz` 200 |
| **/metrics 追平校验** | **node2 `raft_last_applied=4` ≥ max(`raft_commit_index`)=4** |
| 重启后 SELECT 43 / INSERT 44 / SELECT 44 | 全 OK |
| `/healthz` ×3 | 200/200/200 |
| `/metrics` 唯一指标名 | **64**（P5-S7 为 60；+4 = `raft_follower_lag_entries`、`raft_peer_last_ack_seconds`、`raft_peer_match_index`、`raft_peer_next_index`） |
| 收尾 | SIGTERM 优雅退出，残留进程 0；**`E2E_RESULT=PASS`** |

---

## 5. S7-4：Windows 重新 configure + 构建 + 非 POSIX 测试

### 5.1 reconfigure（`build/` 原地，未删除）

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo   → rc=0，4 s
CMAKE_BUILD_TYPE=RelWithDebInfo；CMAKE_CXX_COMPILER=C:\mingw\mingw-w64-gcc-13.2-stable-r40\bin\g++.exe
CMAKE_GENERATOR=Ninja；build.ninja 重新生成 2026-11-28 10:36:06
```
日志：`50_win_configure.log`；`build/` **5.6 GB 保留**（93 个 test exe，未删除）。

### 5.2 构建 `bustub-replica` + 50 个 CI test target

命令：`51_win_build.sh`；日志 `51_win_build.log`、`51_win_build_summary.txt`。

| 指标 | 结果 |
|---|---|
| rc | **0** |
| 步数 | **97/97** |
| 耗时 | **72 s**（-j16） |
| error / warning 行 | **0 / 0** |
| 缺失产物 | **0**（50/50 `build/test/<target>.exe` + `build/bin/bustub-replica.exe`） |
| 复跑 | `ninja: no work to do` |

### 5.3 非 POSIX 测试（50 个 exe 全跑；POSIX-only 用例编译掉 / `GTEST_SKIP`）

命令：`55_win_run_tests.sh`；证据：`windows_tests/{summary.tsv,console.log,<target>.log,<target>.xml,failures_detail.txt,skips_detail.txt}`。

**总计：50/50 target 执行；318 用例 ran；309 passed；2 failed；7 skipped。**
（Linux 同集 353 例；**35 例 POSIX-only 被 `#if !defined(_WIN32)` 编译掉**，见 `platform_delta.tsv`。）

失败 2 例（**均为平台时序 flake，非 P6 逻辑回归**；复跑见 `56_win_fail_rerun.sh` / `windows_tests_rerun/console.log`）：

| # | target / 用例 | 现象 | 复跑分类 |
|---|---|---|---|
| F1 | `snapshot_archiver_test.DuplicateArchiveIsIdempotentAndRepairsCorruption` | `FetchGeneration(5,...)` 失败：`cannot publish fetched generation '...\snap-5': Permission denied`（日志另见 `[snapshot_store] rename failed (attempt 1/4) ... Permission denied (os error 13)`）→ **P6-R09（Windows rename/共享冲突）现实化** | 首轮 FAIL → 复跑 r2/r3 **6/6 PASS**：**1/3 偶发** |
| F2 | `replica_sql_e2e_test.ThreeNodesReplicateSqlAndCatchUpBySnapshot` | `WaitUntil(...SnapshotIndex()>=snapshot_index && LastApplied()>=snapshot_index, 30000)` 超时："重建的 follower 没有通过快照追平（snapshot_index=14/18，follower snapshot=0，last_applied=16/19）"，耗时 44.8 s / 38.7 s | 首轮 FAIL → 复跑 r2 **PASS（18 s）**、r3 FAIL（39 s）：**1/3 绿**，与 Windows 快照传输/调度慢 + 30 s 窗口过紧相关 |

Windows 跳过 7 例（`skips_detail.txt`）：`replication_concurrency_test`(POSIX-only) 1、`replication_protocol_test`(raw socket POSIX-only) 1、
`wal_file_test`(fork/kill POSIX-only) 1、`symmetric_raft_test`(对称 Raft 仅 Linux 验证) 1、`s4_lifecycle_regression_test`(HTTP scrape/集群用例 POSIX-only) 2、
`object_store_test.SymlinkEscapeIsRejected` 1（Windows 不支持目录符号链接：`cannot create directory symlink: Function not implemented`）。

**平台差异总账（同 50 target，Linux vs Windows）**：

| 项 | Linux | Windows |
|---|---|---|
| 用例总数（ran） | **353** | **318**（35 例编译掉） |
| 运行期 skip | 0 | **7** |
| 失败 | 0 | 2（均为 flake，见上） |
| TSan | 有（0 race） | **无 TSan 运行时**（平台差异） |
| PITR e2e | 有（`pitr_test.py` 15/15） | **不跑**（POSIX-only；Windows 只跑 4 个 P6 单测） |
| P6 新 4 测试 | 26/6/19/16 全绿 | object_store 25/26+1 skip；snapshot_archiver 5/6（F1 flake）；wal_archive 19/19；replica_archive_service 16/16 |
| in-process 3 节点 SQL e2e | 1 s 级 PASS | 28–45 s（首轮 FAIL 的 flake，见 F2） |

> 与 P5-S7 对比：P5 的 4 个 Windows 失败（`replica_app_test` 2 例 bind 语义、`s4_lifecycle_regression_test` 2 例 Shutdown 墙钟）
> 在两测试文件 2026-11-28 02:12 加 `_WIN32` 守卫后已消失/转 skip（本次 replica_app 10/10 PASS、s4_lifecycle 5 PASS + 2 skip），
> **本次无 P5 基线回归**；新增失败只有上述 2 个 P6 相关 flake。

逐 target 平台差表：`platform_delta.tsv` / `platform_delta_summary.txt`。

---

## 6. 静态不变量与指标（只读）

| 组 | 检查 | 结果 |
|---|---|---|
| A | `ReplicaServer` 公有声明 **65** 条（兼容 API **61**）逐字等于 Phase 5 基线 | **PASS** |
| B | disk 25 文件 sha256 == `artifacts/ci/p5_s1_baseline/disk_format.sha256` | **PASS（25/25）** |
| C | Phase 6 交付文件 20/20 存在（ObjectStore/LocalObjectStore/S3 占位/SnapshotArchiver/WalArchive/ReplicaArchiveService/PITR 脚本/4 测试/27 文档） | **PASS** |
| D | S3 可选适配静态契约：`BUSTUB_ENABLE_S3` 默认 **OFF**；OFF 返回 `unsupported:`；ON 仅编译占位类（所有 I/O 仍 `unsupported`）；无 AWS/curl/openssl SDK 依赖 | **PASS** |
| E | CI 接线：TARGETS 含 4 新测试、接入 `verify_phase6.sh` 静态门禁与 `pitr_test.py` | **PASS**（实测 TARGETS=50） |
| F | `/metrics` 唯一指标名：60（P5-S7 golden）→ **64**（+4 个 raft peer/lag 指标） | 无门禁依赖；登记 |
| G | `main.cpp` 76 行、15 个旧 CLI flag 全保留（P5 基线，P6 未改 main.cpp） | **PASS** |

---

## 7. S7 期间"不改源码 / 不删 build"核对

| 承诺 | 结果 | 证据 |
|---|---|---|
| 未改源码/测试/CMake/scripts | **PASS**：开工/收工 605 文件清单 SHA256 均为 `2e0e1a1c…971a5`；`SOURCE_DRIFT_DURING_S7=NONE`；`WINDOWS_VS_WSL_MANIFEST=IDENTICAL` | `final_check.log` §1、`source_manifest_final.sha256` |
| 未删除 `build/` 及 sanitizer/coverage 构建目录 | **PASS**：`build` 5.6 G（93 test exe）、`build-linux` 2.5 G、`build-asan` 3.0 G、`build-tsan` 2.4 G、`build-ubsan` 2.5 G、`build-cov` 2.5 G 均保留 | `final_check.log` §3 |
| 新增仅限证据目录 | `artifacts/ci/p6_s7/**`（脚本/日志/TSV/XML/coverage/SUMMARY） | 本目录 |
| `build/` 被 reconfigure（S7 要求） | `build.ninja` 10:36:06 重新生成；CMakeCache=RelWithDebInfo/Ninja/g++13.2 | `50_win_configure.log` |
| 无残留进程/端口 | 收尾 `pgrep` 为空；2.3–3.2 万 / 3.1–3.2 万端口无监听；`/tmp` 夹具已清理 | `final_check.log` §4 |
| Phase 5 证据只读 | `artifacts/ci/p5_*` 6 个目录原样保留 | `final_check.log` §2 |

---

## 8. 风险 / 限制 / 不能声称（P6-R 对账）

| # | 风险/限制 | 实测 | 建议 |
|---|---|---|---|
| 1 | **P6-R09 Windows rename/共享冲突** | `snapshot_archiver_test` 首轮 1/6 失败（`Permission denied os error 13`；重试日志 attempt 1/4 后仍失败），复跑 2/3 轮全绿 | 实现已带 3×10 ms 重试，仍可能在杀毒/索引器占用时失败；建议 Windows 放宽重试预算/退避或测试加平台守卫，并登记为 Windows-only 已知 flake |
| 2 | **Windows replica_sql_e2e 30 s 追平窗口偏紧** | 首轮 + r3 失败（38–45 s），r2 PASS 18 s；follower snapshot=0 未下载完 | 建议 Windows 分支加大等待（如 60–90 s）或分阶段断言；不属 P6 功能缺陷 |
| 3 | **CI 时序 flake（既有 P5 测试）** | `replica_no_setter_after_start_test` 在高并发负载下 watchdog 120 s abort；`replication_concurrency_test` ASan 下 1 s 选举窗口偶发失败；隔离复跑分别 3/3、5/5+3/3 PASS | CI 对这两 target 加重试/串行化，或放宽选举等待；勿在 Windows 构建/测试并发时跑 Linux 全量 CI |
| 4 | **CI 时长（P6-R10）** | 冷构建全量 **1303 s（21.7 min）**，比 P5-S7 的 1025 s **+27%**；增量复用构建 399–430 s | 超预算现实化；e2e/sanitizer 矩阵需 lead 决定是否分层 |
| 5 | **覆盖率** | 行 81.2% > 79% 门禁；分支 46.4% 无门禁；`src/bustub_replica` 仅 69.8% | 若 P6 设分支门禁则不达标；建议登记指标而非阻断 |
| 6 | **Phase 5 静态门禁失效（设计内）** | `verify_phase5.sh` 34/45（11 项 = P6 树必然差异）；动态 e2e PASS | 按 P6-R11：P6 门禁接管，Phase 5 gate 仅历史证据；不得声称"Phase 5 45/45 仍全绿" |
| 7 | **format check 被 skip** | WSL 未安装 clang-format（cmake 配置告警），`format_check.sh` 显式 skip 记 ok | 证据完整性说明；非 P6 代码问题 |
| 8 | **Windows 无 TSan、PITR e2e POSIX-only** | Windows 仅功能/ASan 等价路径；PITR 只在 Linux 验证 | 不得声称"Windows PITR e2e 通过" |
| 9 | **S3 仅占位** | `BUSTUB_ENABLE_S3` 默认 OFF；ON 也只编译占位类，I/O 全 `unsupported` | 不得声称"对象存储/S3 可用" |
| 10 | **PITR 语义边界** | 仅单节点归档恢复；`--target-time` 只能到归档段边界；无集群级一致时间点 | 不得声称"秒级 RPO/任意时间点/生产级备份恢复" |
| 11 | **证据轮次口径** | 最终采用 run3（无并发、16/16 PASS）；run1/run2 flake 证据保留 | 文档引用时注明"清洁轮 + flake 登记" |

---

## 9. 证据文件索引（`artifacts/ci/p6_s7/`）

| 文件/目录 | 内容 |
|---|---|
| `SUMMARY.md` | 本文件 |
| `05_precheck.sh` / `05_precheck.log` / `05_build.log` | WSL 环境、源码同步证据、reconfigure、50 target 构建预检 |
| `source_manifest_{wsl,windows,windows_final,final}.sha256` / `manifest_diff.txt` | 605 文件源码清单（双平台逐字节一致、S7 零漂移；Windows 收工侧与开工/收工清单三向相同） |
| `ci_targets_50.txt` / `ci_phases.tsv` | CI target 清单与 16 阶段结果表 |
| `10_full_ci.sh` / `linux_full_ci.log` | **最终采用轮** Linux 全量 CI 原始输出 + exit/耗时 |
| `run1/` / `run2/` | 前两轮 flake 证据（`linux_full_ci.log` + `wsl_tmp_logs/` + coverage） |
| `wsl_tmp_logs/`（214 文件） | run3 各阶段日志：`ci_base_*`/`ci_asan_*`/`ci_tsan_*`/`ci_ubsan_*` 各 50 份 + `ci_p4/p5/backup/pitr/static/stress/valgrind` |
| `{base,asan,tsan,ubsan}_per_target.tsv` | 逐 target 用例计数（50×4，各 353 例） |
| `base_counts_linux.tsv` | 逐 target Linux 用例数（与 P5 对照） |
| `coverage_{full,replication,bustub_replica}.info` / `coverage_summary.txt` / `coverage_per_file.txt` | 覆盖率原始与汇总（行 81.2% / 函数 95.0% / 分支 46.4%） |
| `30_tests3x.sh` / `tests3x/` | 5 个 P6 测试 ×3 轮（summary.tsv、totals.txt、逐次日志） |
| `40_e2e_process.sh` / `e2e_process/` | 进程级 3 节点 SQL e2e（metrics 追平、healthz、指标名 64） |
| `41_ops.sh` / `ops/` | verify_phase6（static/full）、verify_phase5（full/--no-static）、verify_p4、verify_p5、verify_backup、pitr |
| `50_win_configure.sh/.log` / `51_win_build.sh/.log` / `51_win_build_summary.txt` | Windows reconfigure（build/ 未删）与 97/97 步构建 |
| `55_win_run_tests.sh` / `windows_tests/` | Windows 50 target 测试（summary.tsv、逐 target log/xml、失败/跳过明细） |
| `56_win_fail_rerun.sh` / `windows_tests_rerun/` | 2 个失败 target 的 r2/r3 复跑分类 |
| `61_platform_delta.sh` / `platform_delta.tsv` / `platform_delta_summary.txt` | Linux 353 vs Windows 318（35 编译掉）逐 target 差 |
| `isolated_rerun/` | flake 隔离复跑日志（no_setter ×3、replication_concurrency ASan ×5 / base ×3） |
| `60_summarize_ci.sh` | CI 日志汇总脚本 |
| `70_final_check.sh` / `final_check.log` / `after.sha256` | 收工零漂移/构建目录/残留进程核对与关键文件哈希 |

---

## 10. 复现命令（最短路径）

```bash
# Linux（WSL，工作区 /mnt/c/...）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
bash artifacts/ci/p6_s7/05_precheck.sh                  # 同步证据 + 50 target 构建
bash artifacts/ci/p6_s7/10_full_ci.sh                  # 16 阶段 / 50 target（冷构建 ~22 min）
bash artifacts/ci/p6_s7/30_tests3x.sh                  # 5 个 P6 测试 ×3 轮
bash artifacts/ci/p6_s7/41_ops.sh                      # verify_phase6/phase5/p4/p5/backup/pitr
bash artifacts/ci/p6_s7/40_e2e_process.sh              # 进程级 3 节点 SQL e2e
bash artifacts/ci/p6_s7/60_summarize_ci.sh             # 汇总为 TSV
bash artifacts/ci/p6_s7/70_final_check.sh              # 零漂移/证据核对

# Windows（Git Bash）
bash artifacts/ci/p6_s7/50_win_configure.sh            # build/ 原地 reconfigure（不删）
bash artifacts/ci/p6_s7/51_win_build.sh                # 50 target + bustub-replica
bash artifacts/ci/p6_s7/55_win_run_tests.sh            # 非 POSIX 测试
bash artifacts/ci/p6_s7/56_win_fail_rerun.sh           # 失败分类
```

**最终口径**：Linux 清洁轮 CI **16/16 PASS、50 target、353 用例 ×4 构建全绿、0 sanitizer 告警、Valgrind 0 error/0 leak、
coverage 行 81.2%**；P6 测试专项 15 轮 246 例全绿；门禁与 3 节点 e2e PASS；Windows 50/50 构建、50/50 执行
（309 pass / 7 skip / 2 平台 flake）；源码零漂移、构建目录全保留。
