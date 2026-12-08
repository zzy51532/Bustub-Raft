# T02 全量 CI 基线报告（WSL / Linux 侧）

> **任务**：`docs/整合/17_Phase4后续执行计划.md` §3 T02「全量 CI 基线」（G0 门禁）
> **角色**：`ci-runner`（只跑构建/测试；未改任何 `src/` / `test/` / `CMakeLists.txt` / 脚本）
> **执行时间**：2026-11-27 08:49–09:25（Asia/Shanghai）
> **平台**：WSL2 Ubuntu（g++ 15.2.0、CMake 4.2.3、Ninja 1.13.2、16 vCPU、15 GiB RAM）
> **工作副本**：`/home/administrator/bustub`（由 Windows 工作区同步）
> **源码基线**：`src/replication/tcp_transport.cpp` mtime 11-27 00:47:40、SHA256 `9f664909…`；
> `src/include/replication/tcp_transport.h` mtime 00:47:49、SHA256 `3c792210…`（与 doc17 §0.1 一致）
> **证据根**：`artifacts/ci/20261127_baseline/`（本报告同目录）与 `%TEMP%\phase4_t02\`

---

## 0. 结论（先看 5 条）

1. **全量 `ci.sh`（非 --quick）在 WSL 上可跑通，但并非 100% 稳定**：共执行 **6 次全量**
   → **4 PASS / 2 FAIL**。两次失败均为**阶段级 flake**（run1 的 ASan 阶段、run3 的 online backup 阶段），
   在捕获到日志的 5 次运行中，**所有 38 个 target 在 base/ASan/TSan/UBSan 四种构建下 0 用例失败**。
2. **主要量化指标全部达标**：TSan **0** 警告（含 lock-order-inversion）；ASan **0** 报告；UBSan **0**
   `runtime error`；Valgrind **0 error / 0 leak**；coverage `src/replication/*` 行覆盖率 **79.8%**
   （4021–4023 / 5040），函数 **92.6%**（349 / 377），≥ **79.0%** 门槛；p4 / p5 / stress 全绿。
3. **失败归因（详见 §5）**：
   - **F1（run1 ASan FAILED）**：无法复现的一次性阶段失败。run1 是同步后第一次运行、ASan 构建有 88 步重建；
     stdout 无任何 per-target `FAILED:` 行、ASan 构建日志 `[88/88]` 成功；测试日志因 WSL `/tmp`（tmpfs）
     随发行版停止而丢失（教训见 §9）。复跑 ASan 测试阶段 ×10（38 target ×10 = 380 个二进制运行）0 失败，
     其后 5 次全量的 ASan 阶段全部 ok。**不能归因到源码**。
   - **F2（run3 online backup FAILED）**：`verify_backup.sh` 起的三节点集群在 10 s 内未选出 leader
     （`raftctl: no leader`）。单独复跑该阶段 **10/10 通过**。**既有 flake（R-Plan-05 类），与源码无关**。
   - 两者都**不是 T04/T05/T09 的源码回归**；按 T02「PASS 或失败已全部归因」口径，可判定为
     **条件性 PASS（Linux 侧）**，flakes 已基线化（§6）。
4. **39 个测试文件全部跑过**：`ci.sh` 的 `TARGETS=38`（按 lead 指示**未改脚本**），缺的第 39 个
   `log_recovery_test` 已手工构建并运行 → **PASS**（1 用例）。每个阶段实际执行 **209 个 gtest 用例**。
5. **Windows 侧未执行**（lead 明确要求「不要触碰 build/（Windows）」）；T02 的 Windows 全量构建/测试
   证据仍为 **OPEN**（`windows_summary.md`）。本报告只覆盖 WSL/Linux 侧。

---

## 1. 同步与预构建（全部可复现）

| 项 | 命令 / 结果 | 证据 |
|---|---|---|
| WSL 启动 | 发行版此前 Stopped；`wsl -d Ubuntu -u administrator` 启动成功 | `sync/preflight.md` |
| 源码同步 | `powershell -NoProfile -ExecutionPolicy Bypass -File scripts/windows/sync_to_wsl.ps1` → `/home/administrator/bustub`（src/test/tools/scripts/CMakeLists.txt） | `sync/sync_to_wsl.log` |
| 逐文件 SHA 对账 | Windows 632 文件 vs WSL：**完全一致**；WSL 仅多 1 个历史残留 `tools/showcase/__pycache__/showcase.cpython-314.pyc`（非源码，忽略） | `sync/sha_win.txt`、`sync/sha_wsl_after.txt`、`sync/sha_diff.txt` |
| docs 额外同步 | `tar -cf - docs \| tar -xf - -C /home/administrator/bustub`（55 文件）。原因：`ci.sh` 的 docs check 会跑 `lint_docs.sh`，而 WSL 旧副本缺 `docs/整合/12–17`；同步后 lint 覆盖 61 个文件（WSL 另有 6 个历史 `docs/superpowers/*` 残留），PASS | `sync/sha_docs_win.txt`、`sync/sha_docs_wsl2.txt` |
| 预构建（关键） | `cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo`（08:53）→ `cmake --build build-linux -j16`（全量默认目标）→ `cmake --build build-linux -j16 --target log_recovery_test`，全部 OK | `sync/preflight.md` |
| 工具二进制时效 | `bin/replicationd`、`bin/raftctl`、`bin/bustub-replica` 于 **08:53** 重新链接（此前为 11-26 16:09–17:14，落后 00:47 源码）。p4/p5/backup 用的是当前源码构建的工具 | 构建输出 |

**基线未被改动**：

- CI 跑完后对 WSL 副本 632 文件重新 SHA256 → 与 Windows 基线一致（无源码漂移）；
- Windows 工作区 632 文件 SHA256 跑前/跑后一致（`WINDOWS_REPO_UNCHANGED`）；
- Windows `build/.ninja_log` mtime 仍为 **11-26 22:55**（未触碰）。

---

## 2. 14 阶段结果矩阵（`bash scripts/linux/ci.sh`，非 --quick）

| # | 阶段（ci.sh 原文） | run1 | run2 | run3 | run4 | run5 | run6 | 备注 |
|---|---|---|---|---|---|---|---|---|
| 1 | build (RelWithDebInfo) | ok | ok | ok | ok | ok | ok | run1 后热缓存（ninja: no work to do） |
| 2 | unit tests | ok | ok | ok | ok | ok | ok | 38 target / 209 用例 / 每次运行 |
| 3 | layer check | ok | ok | ok | ok | ok | ok | `[layers] ok：core 不依赖 test harness` |
| 4 | docs check | ok | ok | ok | ok | ok | ok | `[docs-lint] ok：61 个文件` |
| 5 | format check | ok* | ok* | ok* | ok* | ok* | ok* | *实际为 `skipped：clang-format 未安装`（非真实通过） |
| 6 | online backup | ok | ok | **FAILED** | ok | ok | ok | **F2**（见 §5）；其余 5 次 + 单独 ×10 全 PASS |
| 7 | p4 deployment drills | ok | ok | ok | ok | ok | ok | 每次约数秒，见 §3 |
| 8 | p5 fault injection + soak | ok | ok | ok | ok | ok | ok | SOAK_SECONDS=20 |
| 9 | stress (repeat + shuffle) | ok | ok | ok | ok | ok | ok | tcp_robustness ×10、replication_protocol ×10 |
| 10 | ASan (Debug) | **FAILED** | ok | ok | ok | ok | ok | **F1**（见 §5） |
| 11 | TSan (data races) | ok (0 races) | ok (0 races) | ok (0 races) | ok (0 races) | ok (0 races) | ok (0 races) | 0 warnings |
| 12 | UBSan (undefined behavior) | ok | ok | ok | ok | ok | ok | 0 `runtime error` |
| 13 | valgrind (memcheck) | ok | ok | ok | ok | ok | ok | 0 error / 0 leak |
| 14 | coverage (src/replication) | ok 79.8% (4020/5040) | ok 79.8% (4021/5040) | ok 79.8% (4021/5040) | ok 79.8% (4021/5040) | ok 79.8% (4023/5040) | ok 79.8% (4023/5040) | 函数 92.6%（349/377） |

汇总：**run1 FAILED（asan）**、**run2 PASS**、**run3 FAILED（online backup）**、**run4 PASS**、**run5 PASS**、**run6 PASS**。
每次全量耗时（热缓存）约 **3 分 18 秒–3 分 23 秒**；run1 因首次增量重建 sanitizer 目标约 **4 分 49 秒**。

---

## 3. 量化指标与关键数字

| 指标 | 结果 | 证据 |
|---|---|---|
| 测试 target 数 | **38**（ci.sh `TARGETS`），每次 base/ASan/TSan/UBSan 各跑 38 个二进制 | `runs/run*/tmp_logs/` |
| 每阶段 gtest 用例数 | **209** 用例/阶段/次运行（38 个二进制合计；`[==========] N tests` 汇总） | 同上 |
| 用例失败数 | 捕获日志的 5 次运行 × 4 构建 × 38 target = **760 个二进制运行，0 失败** | `runs/run{2..6}/tmp_logs/` |
| TSan | **0** 条 `WARNING: ThreadSanitizer`（含 lock-order-inversion、data race） | `tsan_warnings.txt`（空）、各 run analysis.txt |
| ASan | **0** 条 `ERROR: AddressSanitizer` / `ERROR: LeakSanitizer`（runs 2–6；run1 例外见 F1） | 同上 |
| UBSan | **0** 条 `runtime error:` | 同上 |
| Valgrind | `replication_protocol_test`（10 用例）`ERROR SUMMARY: 0 errors`，`All heap blocks were freed -- no leaks are possible` | `runs/run*/ci_valgrind.log` |
| coverage（行） | **79.8%**（4021–4023 / 5040）；门槛 ≥79.0% **达标** | `runs/run*/ci_cov_repl.info` + stdout |
| coverage（函数） | **92.6%**（349 / 377） | 同上 |
| doc11 §8 基线对比 | 3982/5039（79.0%）→ 4021–4023/5040（79.8%），**+39~+41 行** | 同上 |
| p4 drills | 6/6 PASS：坏配置拒绝、3 节点提交 20 条、SIGTERM 恢复、kill leader 后 **358 ms** 重选、滚动重启、备份恢复（log=35） | `runs/run*/ci_p4.log` |
| p5 drills | 6/6 PASS：fault injection、crash matrix、20 s soak（240 条 ACK、3 副本追平、max RSS 5392 KB、max threads 8） | `runs/run*/ci_p5.log` |
| stress | 6/6 PASS | `runs/run*/ci_stress.log` |
| online backup | 全量内 5/6 PASS + 单独 ×10 = **10/10 PASS**；唯一失败见 F2 | `runs/run3/ci_backup.log`、`targeted/backup_repeat/` |
| layer check / docs check | 6/6 PASS（docs 61 文件） | stdout |
| format check | 6/6 **skipped**（环境无 clang-format） | stdout |

---

## 4. 覆盖率明细

- 命令：`lcov --capture ... → lcov --extract ... "src/replication/*" → lcov --summary`（ci.sh 内置）。
- 结果：`lines.......: 79.8% (4021 of 5040 lines)` / `functions...: 92.6% (349 of 377 functions)`
  （run2–4 为 4021/5040；run5–6 为 4023/5040——覆盖到的线程/分支不同，属正常抖动，均 79.8%）。
- 原始提取件：`runs/run*/ci_cov_repl.info`（约 200 KB/次）；全量 `ci_cov.info`（4.3 MB/次）未入库，只保留在
  `%TEMP%\phase4_t02\run*\ci_cov.info`。

---

## 5. 失败列表与归因（重要）

### F1 — run1：ASan 阶段 FAILED（未复现）

- **现象**：run1 `===== CI summary =====` 中 `asan FAILED`，其余 13 阶段 ok；`RESULT: FAILED`、RC=1。
  但 run1 stdout 中**没有任何** `FAILED: build-asan/test/<target>` 行；ASan 构建日志 `/tmp/ci_build_build-asan.log`
  为成功完成的 `[88/88]`（含 38 个 test 链接、无 error/FAILED 行）。
- **证据缺口**：WSL 的 `/tmp` 是 tmpfs；run1 结束后发行版自动停止，`/tmp/ci_asan_*.log` 全部丢失
  （仅 stdout 摘要被 monitor 捕获，见 `runs/run1_monitor_capture.txt`）。可复核的构建侧证据：`build-asan/test/`
  下 **38 个可执行文件**均为 **08:55:38–08:55:44** 链接（`lib/libbustub.a` 08:55:38），即 run1 的 ASan 构建
  对全部 target 成功。
- **复现尝试**：单独重复 ASan 测试阶段 **×10**（38 target ×10 = 380 个二进制运行，`ASAN_OPTIONS=detect_leaks=1`）
  → **0 失败、0 sanitizer 报告**（`targeted/summary.txt`）；其后 run2–run6 共 5 次全量的 ASan 阶段全部 ok。
- **归因**：一次性环境/阶段级失败，**无法归因到源码**（run1 是唯一有 88 步 sanitizer 增量重建的运行；
  构建完成后二进制被后续 6 次运行复用且全部通过）。建议 T03 在证据缺口里登记；若 S4 严守“一次干净 PASS”，
  可在需要时重跑 ASan 阶段（当前已有 run2/4/5/6 的 ASan ok 证据）。

### F2 — run3：online backup 阶段 FAILED（既有 flake）

- **现象**：run3 的 `online backup` 阶段失败，日志（`runs/run3/ci_backup.log`）：

  ```text
  [verify] ports: 43397 45843 57203 (restore: 34563)
  [verify] 等待 leader ...
  raftctl: no leader
  ```

  即 `verify_backup.sh` 起 3 个 `replicationd`（随机端口）后，`wait_leader`（200 × 50 ms = 10 s）超时。
- **影响面**：仅该阶段；run3 的 p4/p5/stress/ASan/TSan/UBSan/Valgrind/coverage 全部 ok。
- **复现尝试**：单独重复 `verify_backup.sh` **×10 → 10/10 PASS**（`targeted/backup_repeat/`）。
- **归因**：**既有 flake**（同类见 doc17 §7 R-Plan-05「测试 flake」；非源码回归——6 次运行源码完全相同）。
  可能根因在 `verify_backup.sh` 的随机端口选取 + 集群启动/选举等待窗口（脚本层，非本任务写范围）。
  建议：登记为已知 flake 基线；若要求 CI 零 flake，需另立 CI 硬化任务（给 `wait_leader` 加 retry/诊断），
  **T02 未改脚本**（遵守 lead 指示）。

---

## 6. flake 基线（T02 第 5 步 + 附加）

| 对象 | 重复次数 | 失败 | 耗时 | 证据 |
|---|---|---|---|---|
| 全量 CI | 6 次 | 2 次阶段失败（F1/F2，见 §5） | 3m18s–3m23s/次（含 run1 4m49s） | `runs/run1..6/` |
| `multi_node_test` | ×20 | 0 | 54.88 s | `targeted/summary.txt` |
| `multi_node_test.LeaderNoopCommitsBeforeRead` | ×10 | 0 | 4.28 s | 同上 |
| `tcp_robustness_test` | ×10 | 0 | 3.74 s | 同上 |
| `symmetric_raft_test` | ×3 | 0 | 3.18 s | 同上 |
| `verify_backup.sh`（online backup 阶段） | ×10 | 0 | — | `targeted/backup_repeat/iter*.log` |
| ASan 测试阶段（38 target） | ×10 | 0 | — | `targeted/summary.txt`（无失败日志） |
| TSan 测试阶段（38 target） | ×3 | 0 | — | 同上 |

---

## 7. 39 个测试文件覆盖说明

- `test/recovery/*.cpp` 32 + `test/replica/*.cpp` 7 = **39**；`ci.sh` `TARGETS` = **38**（唯一缺口
  `log_recovery_test`，与 doc17 §0.1/B3 一致）。
- 按 lead「不要修改源码/脚本」的指示，**没有**把 `log_recovery_test` 加进 `ci.sh`；改为手工构建 + 运行：
  `./build-linux/test/log_recovery_test --gtest_brief=1` → `[ PASSED ] 1 test`（rc=0；
  `targeted/flake/log_recovery_test.log`）。
- 因此“39 个测试文件均有已跑记录”为 **满足（38 自动 + 1 手工）**；T02 原产出「ci.sh 的 39-target 版本」
  仍是 OPEN（一行 `TARGETS` 改动，留给 lead/T16）。

---

## 8. 与 T02 / G0 验收判据对照

| 判据（doc17 §3 T02、§5 G0） | 结果 | 判定 |
|---|---|---|
| 全量 `bash scripts/linux/ci.sh`（非 quick）`RESULT: PASS` | 6 次中 4 次 PASS（run2/4/5/6）；2 次阶段 flake 已归因/基线化 | **条件性满足** |
| TSan 0（含 lock-order-inversion） | 0 警告（6 次全量 + ×3 复跑） | **满足** |
| ASan / UBSan 0 | 0 报告 / 0 runtime error（run1 一次不可复现例外，已记录） | **满足（带 F1 注记）** |
| coverage `src/replication/*` 行覆盖率 ≥ 79.0% | 79.8%（4021–4023/5040），函数 92.6% | **满足** |
| 39 个 test 文件均有“已跑”记录 | 38 自动 + `log_recovery_test` 手工 PASS | **满足**（ci.sh 39-target 版本 OPEN） |
| flake 基线表完整 | §6 完成 | **满足** |
| Windows 全量构建 + 可运行 target 全绿 | **未执行**（lead 指示不触碰 Windows `build/`） | **OPEN** |

**G0（Linux 侧）判定建议：条件性 PASS**——量化指标达标、失败均为已基线化的阶段 flake；
Windows 侧证据仍缺，需另行补齐。

### G0 验收记录（doc17 §6.6 模板）

```text
Gate: G0（Linux 侧）        任务: T02        日期: 2026-11-27
执行人/角色: ci-runner       平台: WSL Ubuntu 24.04 / WSL2 6.18.40.1 / 16 vCPU / 15 GiB
命令: bash scripts/linux/ci.sh   （全量，非 --quick；6 次）
结果: 条件性 PASS（4/6 全量 PASS；2 次阶段 flake：F1 ASan、F2 online backup）
关键数字: 38 target × 209 用例/阶段；TSan 0；ASan/UBSan 0（除 F1）；coverage 79.8% 行 / 92.6% 函数
失败项: F1 run1 ASan（不可复现）、F2 run3 online backup（既有 flake，10/10 单独复跑通过）
证据路径: artifacts/ci/20261127_baseline/（runs/、targeted/、sync/）
备注: Windows 侧未跑（按要求）；ci.sh 未改（38 target）；format check 因无 clang-format 而 skipped
```

---

## 9. 偏差、限制与经验

1. **Windows 侧未执行**：遵守 lead「只跑构建/测试、不要触碰 build/（Windows）」。Windows 全量构建 +
   39 test 的证据仍缺（`windows_summary.md`）。
2. **未改任何仓库文件**：`ci.sh` 仍 38 target；未改 `src/`/`test/`/`CMakeLists.txt`；Windows 工作区只有本证据目录
   `artifacts/ci/20261127_baseline/` 为新增（T02 写范围允许），源码 SHA256 不变。
3. **docs 额外同步**到 WSL 副本（非 Windows 改动），否则 docs check 会检查过期副本。
4. **format check 实际 skipped**（环境无 clang-format）：不能算真实“格式检查通过”。
5. **WSL `/tmp` 是 tmpfs**：run1 日志在发行版停止后丢失（F1 无法复核的直接原因）。后续每次运行结束都在
   同一 WSL 会话内把 `/tmp/ci_*` 拷到 Windows；这是本任务最重要的经验改进。
6. run1 期间 ASan/TSan/UBSan/coverage 构建目录为首次增量重建（同步后 mtime 刷新），run2–6 为热缓存
   （`ninja: no work to do`），所以后 5 次每次仅约 3 分 20 秒。
7. p5 soak 使用 ci.sh 内默认 `SOAK_SECONDS=20`（DoD §6.2 写的是 60，本任务未改脚本）。
8. 未跑 `verify_p4/p5` 的更长 soak、未做 Windows 侧 B9 红测登记（均超出本子任务/平台范围）。

---

## 10. 证据路径与复现命令

**证据包（本目录）**

```text
artifacts/ci/20261127_baseline/
├── summary.md                  # 本报告
├── runs/run1_monitor_capture.txt   # run1 唯一存留输出（stdout 摘要，日志已丢）
├── runs/run{2..6}/             # 全量运行：ci_full_stdout.log、analysis.txt、ci_p4/p5/stress/backup/valgrind、
│   └── tmp_logs/               #   各 target base/asan/tsan/ubsan 日志、ci_cov_repl.info
├── targeted/                   # backup_repeat/、asan_repeat/、tsan_repeat/、flake/、summary.txt
├── sync/                       # sync_to_wsl.log、sha_win.txt、sha_wsl_after.txt、sha_diff.txt、docs 哈希、preflight.md
└── scripts/                    # 本次使用的驱动脚本（run_full_ci.sh 等，均为临时脚本，未入库改动）
```

`%TEMP%\phase4_t02\` 保存同一份证据的超集（含每次 run 的完整 `ci_cov.info` 4.3 MB）与全部临时脚本。

**复现命令（WSL）**

```bash
# 0) 启动 + 同步（Windows 侧）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/windows/sync_to_wsl.ps1

# 1) 配置 + 预构建（保证工具/新测试 target 与当前源码一致）
wsl -d Ubuntu -u administrator -- bash -lc 'cd /home/administrator/bustub && \
  cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && \
  cmake --build build-linux -j16 && \
  cmake --build build-linux -j16 --target log_recovery_test'

# 2) 全量 CI（非 quick）
wsl -d Ubuntu -u administrator -- bash -lc 'cd /home/administrator/bustub && bash scripts/linux/ci.sh'

# 3) 立即把 WSL /tmp 证据拷出（发行版停止后 /tmp 会被清空）
wsl -d Ubuntu -u administrator -- bash -lc 'cp /tmp/ci_*.log /tmp/ci_*.info /mnt/c/Users/Administrator/AppData/Local/Temp/phase4_t02/'
```

---

## 11. 建议 lead 决策项

1. **T03 引用本报告 §5/§6**：F1/F2 均为 flake，不阻塞 S4；但需在终审“证据缺口/假绿”清单里登记。
2. **Windows 侧 T02 仍 OPEN**：需安排 Windows 全量构建 + 39 test（不属本子任务；本任务被要求不碰 Windows build/）。
3. **ci.sh 补 `log_recovery_test` 一行**（T02 允许的唯一脚本改动）未做，留给 lead/T16；当前用“38 自动 + 1 手工”覆盖。
4. 若要“零 flake 全量 CI”，建议新增 CI 硬化任务（`verify_backup.sh` 的 `wait_leader`/端口重试），
   本任务不改脚本、只提供复现数据。
5. 若 S4 门禁要求“一次干净全量 PASS”，可采纳 run2/run4/run5/run6 任一（日志齐全，`RESULT: PASS`）。
