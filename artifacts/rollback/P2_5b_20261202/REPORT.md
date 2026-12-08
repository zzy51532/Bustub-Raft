# P2-5b 完成报告：format 既有红清零（10 文件纯格式化 + 基线定向收紧）

> **结论：P2-5b 完成** —— format 既有红 **10 → 0**（4 个任务书授权文件 + 6 个同属 P2-5b 范围的
> P1-4 时代既有红，范围扩展已获 lead 批准）。
> 用固定 `clang-format 19.1.5` 对 **10 个** 文件做纯格式化（第二遍 `-i` 0 diff），
> `format_check.sh --files` **10/10 PASS**、`format_check.sh` 全 scope **PASS**（红 10 → 0）；
> format ratchet 基线**定向 10 行**（其余 166 行逐字节不变）：**debt 81 → 74（−7）**、
> clean 89 → 96、条目 170 不变；`disk_format.sha256`（disk 25 冻结清单）按 P2-0 先例
> **定向重基线 2 条**（wal_log.h / wal_log.cpp，其余 23 条不动）。
> `ci.sh --quick` 终验 **PASS**（`CI_RC=0`，13 阶段全 ok，format check = ok；
> 66/66 单测 target 日志 0 FAILED = **582 passed + 6 设计内 skipped**）；
> 构建 `replicationd`/`raftctl`/`bustub-replica` **rc=0**，CLI 冒烟通过。
> 纯格式自证：10/10 代码 token 流逐 token 相等、注释文字词序列相等、include 集合/顺序不变；
> 静态门禁全绿：`verify_dir1 --static-only`、`verify_phase6 --static-only`、`lint_docs`、
> `check_layers`、`code_shape --check` 全部 PASS。

| 项 | 值 |
|---|---|
| 阶段 | **P2-5b**（49c §0.1 / P2-0 REPORT §7.2、§8：P1-4 时代剩余 format 既有红） |
| 日期 | 2026-12-02（Asia/Shanghai；WSL2 Ubuntu / gcc + cmake + ninja） |
| clang-format | **19.1.5**（`$HOME/.local/opt/clang-format-19.1.5/bin/clang-format`，`--version` 落盘） |
| 格式化文件 | **10/10**（4 个任务书授权文件 + 6 个同属 P2-5b 范围的 P1-4 既有红，见 §1） |
| format 基线 | 170 条不变；**clean 89→96 / debt 81→74（−7）**；只改 10 行 |
| disk 25 基线 | 25 条不变；只改 `wal_log.h/.cpp` **2 条哈希** + 4 行说明 |
| 等价性 | 10/10 `code_tokens_equal=True`；`comment_words_equal=True`；include 集合与顺序不变；`clang-format -i` 幂等（0 diff） |
| 静态门禁 | **全 PASS**（§5） |
| `ci.sh --quick` | **PASS**（2026-12-02 09:59:07→10:00:08，`CI_RC=0`；13 阶段全 ok，format check = ok；66/66 target 日志 0 FAILED = 582 passed + 6 设计内 skipped） |
| 构建 / 冒烟 | `replicationd` / `raftctl` / `bustub-replica` **build rc=0**；`--help` rc=0（2 个），`raftctl` 无参 usage rc=2（设计行为） |
| 回滚 | `artifacts/rollback/P2_5b_20261202/`（13 文件副本 + `SHA256SUMS`；`_meta/rollback.sh --yes` 一键回滚） |

---

## 1. 范围与「4 → 10」的偏差（已获 lead 批准）

- **任务书原口径**：清「剩余 4 个」format 既有红，文件为
  `src/include/bustub_replica/{archive_coordinator,replica_app,replica_archive_service,replica_builder}.h`。
- **执行时实测**：`format_check.sh` 全 scope 红名单是 **10 个**，不是 4 个。除上述 4 个外，
  另外 6 个同属 P1-4 时代既有欠账：
  `src/include/bustub_replica/replica_readiness.h`、
  `src/include/replication/{filesystem_retry,snapshot_archiver,wal_archive,wal_log}.h`、
  `src/replication/wal_log.cpp`（mtime/ctime 均 2026-11-30，非本批改动；与
  `artifacts/rollback/P2_B0_20261202/REPORT.md` §7.2「剩余 10 个既有红」逐字一致）。
- **「4 个」的来源**：`artifacts/rollback/P2_2a_20261202` 报告 §4.3 写「既有红 4 个」，但其原始
  `artifacts/ci/p2_2a_20261202/after/format_full.log` 实际列出 **10 个**；其
  `format_full_redlist.txt` 只截取了 4 条 → 计数口径错误。本批实测证据：
  `_meta/evidence/format_check_full_before.log`、`_meta/evidence/format_redlist_before_10.txt`。
- **处置**：P2-0 REPORT §7.2/§8 已明确这 10 个归 **P2-5b**；要让任务书第 4/5 步（format 全 scope
  PASS、`ci.sh --quick` 无 format 红）成立必须清全部 10 个。已向 lead 报告并获批准扩展到 10 个
  （lead 回复「扩展到 10 个文件可以」）。仍遵守边界：**只格式化、不改逻辑**，不做 P2-4。

## 2. 改动面（12 个文件 = 10 源文件 + 2 基线文件；ci.sh 仅冻结未改）

| # | 文件 | before（行 / sha256 前 8） | after（行 / sha256 前 8） | diff（+增/−删，hunks） | 变化类型 |
|---|---|---|---|---|---|
| 1 | `src/include/bustub_replica/archive_coordinator.h` | 319 / `e8a84c2e` | 320 / `7b146211` | +2/−1，1 hunk | 注释折行 |
| 2 | `src/include/bustub_replica/replica_app.h` | 406 / `070da703` | 405 / `b10190f3` | +12/−13，5 hunks | 成员注释对齐/折行 |
| 3 | `src/include/bustub_replica/replica_archive_service.h` | 150 / `e908df80` | 150 / `511517ae` | +2/−2，1 hunk | 注释折行 |
| 4 | `src/include/bustub_replica/replica_builder.h` | 218 / `61248217` | 217 / `d99e599a` | +10/−11，2 hunks | 枚举注释对齐 |
| 5 | `src/include/bustub_replica/replica_readiness.h` | 43 / `f2e5b4b7` | 43 / `5a40f4dd` | +4/−4，1 hunk | 注释折行 |
| 6 | `src/include/replication/filesystem_retry.h` | 43 / `a1d45c4b` | 43 / `63236a18` | +2/−2，1 hunk | 签名折行 |
| 7 | `src/include/replication/snapshot_archiver.h` | 192 / `3ff6ac00` | 191 / `a16a9d3b` | +12/−13，4 hunks | 成员注释对齐/折行 |
| 8 | `src/include/replication/wal_archive.h` | 189 / `52d12d8e` | 189 / `a8c4a454` | +23/−23，4 hunks | 成员注释对齐 |
| 9 | `src/include/replication/wal_log.h` | 205 / `9ac8698d` | 205 / `fd576e96` | +7/−7，1 hunk | 成员注释对齐 |
| 10 | `src/replication/wal_log.cpp` | 800 / `18833b18` | 800 / `946be2b3` | +5/−5，3 hunks | 长表达式折行 |
| 11 | `scripts/linux/format_baseline.txt` | 176 行 / `ad93d99f` | 176 行 / `93592568` | 10 行替换 | 7 条 debt→clean + 3 条 clean 哈希同步 |
| 12 | `artifacts/ci/p5_s1_baseline/disk_format.sha256` | 55 行 / `781c0b40` | 59 行 / `477c88f5` | +4 行说明 + 2 条哈希 | 仅 wal_log.h/.cpp 格式化重基线（§4.2） |

- 逐文件 unified diff（before 副本 vs 当前）：`_meta/evidence/diffs/*.diff`（10 份）。
- 行数/字节全表：`_meta/evidence/summary_10files.tsv`。
- `scripts/linux/ci.sh`：**未修改**（冻结副本 sha256 = `7a69d363…`，与冻结时刻当前文件一致；
  该文件正被并行任务 P2-3 S0 修改，本批只读+冻结，不参与改动面）。

## 3. 纯格式自证（核心证据）

脚本复用 P2-0 同口径实现：`_meta/check_pure_format.py`；结果
`_meta/evidence/pure_format_proof.txt|.json`（`files=10 failed=0 -> PASS`）。

1. **代码 token 流逐 token 相等**：剥离注释与 `#include` 后，10/10 `code_tokens_equal=True`
   （含 `wal_log.cpp` 的字符串拼接折行：只有换行位置变化，token 序列不变）。
2. **注释文字词序列相等**：10/10 `comment_words_equal=True`（允许折行、加/减 `//` 前缀与 `*`
   装饰，不允许改字）。注：3 个文件整文件去空白后不完全相等（`no_ws_equal=False`），
   差异经定位**全部是注释折行导致的 `//` 标记增减**，不涉及代码字符（`_meta/evidence/`，
   见 check_pure_format.py 输出明细）。
3. **include 集合与顺序逐字不变**：10/10 `include_set_equal=True`、`include_order_changed=False`。
4. **幂等**：`clang-format -i` 第二遍后 10/10 sha256 与第一遍完全相同（0 diff）：
   `_meta/evidence/idempotency_10.txt`（对比 `after_format_pass1_10.sha256` /
   `after_format_pass2_10.sha256`）。
5. **行尾不漂移**：`wal_log.h` / `wal_log.cpp` 为 CRLF（205/800 行），格式化后 CRLF 数不变
   （`before_crlf == after_crlf`），其余 8 个 LF 文件仍为 LF。
6. **行为面未变**：token 流相等 + 全量测试（待 lead 终验，见 §6）双重保证。

## 4. 基线定向更新（不全量重写）

### 4.1 `format_baseline.txt`：只改 10 行

- 脚本：`_meta/update_format_baseline_10.py`（`--check` 预演 + `--apply` 写入 + 写后核验）。
- 变化：**7 条 debt → clean**（replica_app / replica_builder / filesystem_retry /
  snapshot_archiver / wal_archive / wal_log.h / wal_log.cpp）；**3 条 clean 仅同步哈希**
  （archive_coordinator / replica_archive_service / replica_readiness——clean 条目每次必检，
  哈希漂移不影响门禁，但同步避免误导）。
- 计数：**entries 170 不变，clean 89→96，debt 81→74（−7）**。
- 写后核验：与改前副本差异恰 **10 行**（`_meta/evidence/baseline_10lines.diff`，20 diff 行 = 10 删 + 10 增）。
- 逐文件 before/after 台账：`_meta/evidence/format_baseline_ledger_10.tsv`；
  改前/改后副本：`_meta/format_baseline.before.txt` / `scripts/linux/format_baseline.txt`。
- 为什么不用 `--update-baseline` 全量重写：按 P2-0/P2-5b 口径，全量重建会把未格式化债务的
  漂移内容重新登记为 debt（**放宽 ratchet**，49b §3.10.2 禁止）；本批只收紧。

### 4.2 `disk_format.sha256`：只改 2 条哈希（wal_log.h / wal_log.cpp）

- **问题**：`wal_log.h` / `wal_log.cpp` 在 Phase 5「disk 25」冻结清单内；格式化改变文件字节 →
  `verify_dir1.sh S3b` / `verify_phase6.sh C1` 会红。与「格式化这 2 个文件」不可同时成立。
- **处置（按 P2-0 先例）**：只更新这 2 条哈希 + 文件头追加 4 行说明，其余 23 条逐字节不动；
  落盘字节格式本身未变（token 流相等 + 格式常量/布局 token 未动）。
  预演/写入/核验脚本：`_meta/rebaseline_disk_format.py`；diff：`_meta/evidence/disk_format.diff`。
- **门禁结果**：`verify_dir1 S3b`（disk 25 = 25/25）与 `verify_phase6 C1` 均 PASS（§5）。

## 5. 静态门禁（全部 PASS）

| 命令 | 结果 | 关键输出 |
|---|---|---|
| `bash scripts/linux/format_check.sh --files <10>` | **PASS** | `ok（--files 指定文件）：10 个文件符合 .clang-format` |
| `bash scripts/linux/format_check.sh`（ratchet 全 scope） | **PASS** | `检查 114 个文件（clean=96 changed=1 new=17）；豁免 debt 73 … 基线共 170 条`；红名单 10 → **0** |
| `bash scripts/linux/verify_dir1.sh --static-only` | **PASS** | `checks: PASS=6 FAIL=0`；S3b disk 25=25/25；S4b 65 条/61 兼容；S4c 逐字 |
| `bash scripts/linux/verify_phase6.sh --static-only` | **PASS** | `[p6] PASS (static only; 4 checks)`；C1 disk 25 |
| `python3 scripts/lint_docs.py` | **PASS** | `[docs-lint] ok：93 个文件` |
| `bash scripts/linux/lint_docs.sh` | **PASS** | 同上（ci.sh docs 阶段同源） |
| `bash scripts/linux/check_layers.sh` | **PASS** | `[layers] ok：core 不依赖 test harness；下层不依赖 bustub_replica/*` |
| `bash scripts/readability/code_shape_check.sh --check`（P2-5a 门禁） | **PASS** | `0 处新增/变差`；仅 2 条 P2-3 `status.h/.cpp` 的 error_api WARN（与 P2-5b 无关） |

证据：`_meta/evidence/{format_check_files_10_after,format_check_full_after,verify_dir1_static_after,verify_phase6_static_after,lint_docs_after,lint_docs_sh_after,layers_after,code_shape_after_final}.log`。

> format 全 scope 的 `changed=1` 与 `new=17` 均为其它批次/并行任务的既有文件（含 P2-2a 新增
> `replica_probe.*`、P2-3 S0 新增 `status.*`），不是本批 10 个文件；本批 10 个均已改为 clean。

## 6. `ci.sh --quick` 与构建（最终 PASS）

### 6.1 第一次尝试失败（外部原因：并发构建损坏归档，非 format）

- **第一次尝试**（09:46:37 起，日志 `_meta/evidence/ci_quick_after_format.log`）：
  **build 阶段失败**，`[60/104] Linking …` 时 `ld.bfd: final link failed: file truncated`
  （链接 `lib/libbustub.a`）。**原因：`build-linux` 被并发构建损坏的归档**（P2-3 S0 在 09:44
  也撞到 `lib/libbustub.a: malformed archive`；lead 在 09:48 重建修复了归档，见 lead 消息与
  `_meta/evidence/ci_quick_build_recovery.log`）。**不是 format 问题**：同一时刻
  `format_check.sh` 全 scope 单独跑是 PASS（§5）。
### 6.2 终验结果（PASS）

命令与日志（`_meta/evidence/`）：

| 项 | 命令 | 结果 |
|---|---|---|
| quick | `bash scripts/linux/ci.sh --quick` | **PASS**，`CI_RC=0`；09:59:07→10:00:08（约 61s，构建已热）；日志 `ci_quick_final.log` / `ci_quick_summary.txt` |
| 阶段表 | — | **13 阶段全 ok**：build(pitr cli) / build / unit tests / layer check / docs check / **format check ok (real, clang-format 19.1.5)** / code shape gate / p6 static gate / dir1 static gate / crash matrix gate ok (28 pts: 25 real + 3 eq) / online backup / p6 pitr e2e / stress x10 |
| 单测 | `ci.sh` unit tests | **66/66 target 日志，0 FAILED**（`ci_quick_unit_tests/`，`ci_quick_unit_tests_summary.txt`）；累计 **582 passed + 6 skipped**；6 个 skip 均为设计内（fork 子进程专用：crash_points_test / crash_matrix_smoke_test / wal_ack_durability_test / snapshot_atomicity_test / install_atomicity_test / recovery_e2e_test 各 1） |
| target 数 | — | **66 = P1-4 的 65 + P2-3 S0 新增 `status_test`**（TARGETS 与 66 个日志逐名匹配，0 missing / 0 extra） |
| 构建 | `cmake --build build-linux -j16 --target replicationd raftctl bustub-replica` | **rc=0**（bustub-replica 重编 main.cpp + 链接；replicationd/raftctl 构建已热）；日志 `build_three_targets.log` |
| CLI 冒烟 | `replicationd --help` / `bustub-replica --help` / `raftctl`（无参） | rc=0 / rc=0 / rc=2（raftctl 无参打印 usage 后退出 2，设计行为）；日志 `cli_smoke_final.log` |

> 终验期间 build-linux 单一写者（先检查 `ninja/cc1plus/ld` 均空闲再启动），无并发构建。
> 并行任务 P2-3 S0 的 `status_test`（14/14）与 `replication_protocol_test`（10/10）在本批
> quick 的 66 target 日志内同样 PASS（0 FAILED）。

## 7. 回滚点

- 目录：`artifacts/rollback/P2_5b_20261202/`（`MANIFEST.md` / `FILELIST.tsv` / `SHA256SUMS`）。
- 冻结 13 个文件（10 源文件 + `format_baseline.txt` + `ci.sh` + `disk_format.sha256`），
  `sha256sum -c SHA256SUMS` 13/13 OK（预演已执行）。
- 一键回滚：`bash artifacts/rollback/P2_5b_20261202/_meta/rollback.sh --yes`
  （还原后按改前哈希复核；回滚后 format 全 scope 会回到 10 红，属预期）。

## 8. 证据索引（`_meta/evidence/`）

| 证据 | 文件 |
|---|---|
| 改前红名单 / 逐文件哈希 | `format_redlist_before_10.txt`、`before_format_10.sha256`、`before_lines_10.txt` |
| 纯格式自证 | `pure_format_proof.txt|.json`、`idempotency_10.txt`、`clang_format_version.txt` |
| 逐文件 diff / 行数字节 | `diffs/*.diff`（10）、`summary_10files.tsv` |
| baseline 更新 | `baseline_10lines_before.txt`、`baseline_10lines_after.txt`、`baseline_10lines.diff`、`format_baseline_ledger_10.tsv`、`baseline_counts_after.txt` |
| disk 基线更新 | `disk_format.diff` |
| 门禁日志 | `format_check_*`、`verify_dir1_static_after.log`、`verify_phase6_static_after.log`、`lint_docs_after.log`、`layers_after.log`、`code_shape_after_final.log` |
| quick/build | `ci_quick_final.log` + `ci_quick_summary.txt`（终验 PASS）；`ci_quick_unit_tests/`（66 份）；`build_three_targets.log`、`cli_smoke_final.log`；attempt1 失败：`ci_quick_after_format.log`（归档损坏）、`ci_quick_build_recovery.log` |

## 9. 已知边界

- 本批**未改任何逻辑**：无签名/常量/测试断言/CMake 改动；`ci.sh`、`format_check.sh`、
  `verify_*.sh` 均未修改。
- 历史证据/快照文件（如 `artifacts/ci/t18_windows_post_s6/*`、`readability_p0_20261202/disk_format.sha256.after`）
  含旧哈希，属**历史快照**，不是 CI 门禁，不回填。
- 与并行任务 P2-3 S0 的写面不重叠（其文件 `status.*`、`status_test.cpp`、`ci.sh`、`CMakeLists`
  均不在本批改动面；本批 10 文件未被其触碰）。
