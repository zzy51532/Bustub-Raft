# P1-S8/S9 完成报告 — 收尾与全量验证（49b §3.10 / §3.11）

> **结论**：**PASS（含 1 个既有失败项，非本次引入）**。P1 收尾两步完成：
> **S8**：CMake 源列表按「raft → tcp/服务端 → 平台 → 既有模块」四组重排 + 注释（`src/replication/CMakeLists.txt` 123→135 行，
> 源集合 38 个 `.cpp` 不变）、删除 `raft_node.cpp` 中已无调用点的 `using raft_internal::InvokeTestHook;` 及 2 行注释 + 1 行 include
> （**纯删除 4 行**，425→421）、`clang-format 19.1.5` 对 2 个旧 `.cpp` + 11 个新 `.cpp` + 4 个内部头 **17/17 干净**；
> **S9**：`docs/代码阅读地图.md` 全量刷新锚点（新增 P1"旧文件→新文件"去向表）、`scripts/run_project_step_by_step.py`
> `DEBUG_VIEWS` **38 条锚点全部改指新文件/新 token**（38/38 可定位、0 条残留旧大文件错位）、README/36/48b/49/00/48/docs/README
> 联动更新；**等价性 V2 107/107 PASS**（最终态全函数体逐 token 等价：raft 97/97 逐字节、tcp 144/144 逐 token，
> 4 个平台分支函数按 D3 白名单重建比对）；四个静态门禁 + `lint_docs.py` 全绿；
> **Linux 全量 `ci.sh` 19 阶段/65 target 跑完**（唯一红为 **format ratchet 的 14 个 P1-4 时代既有欠账**，与 P1-S0/S1 红名单逐项相同，见 §7）；
> **Windows 65/65 target 构建 0 error**、519 例 **459 PASS / 0 断言失败 / 59 SKIP / 1 平台边界失败**（PITR 进程级 e2e 的 MinGW `system()`
> 引号限制，见 §9）。回滚基线 12 文件 + `_meta/rollback.sh` 已就绪。

| 项 | 值 |
|---|---|
| 阶段 | **P1（49b）S8 + S9**（P1 收尾；P1 整体完成报告见 [`docs/整合/50_P1代码拆分完成报告.md`](../../../docs/整合/50_P1代码拆分完成报告.md)） |
| 基线 | `artifacts/rollback/P1_S8S9_20261202/`（S7 after 工作区，12 文件备份 + `SHA256SUMS` + `MANIFEST.md`） |
| S8 改动面 | `src/replication/raft_node.cpp` 425→**421**（−4 纯删除）；`src/replication/CMakeLists.txt` 123→**135**（重排+注释，源集合不变） |
| S9 改动面 | 10 个文档/脚本文件（见 §2 表）+ 新增 `docs/整合/50_P1代码拆分完成报告.md` |
| 行数核对 | `tcp_transport.cpp` **793 行**（任务要求值，确认 PASS）；`raft_node.cpp` S7 收口 **425 行**（任务要求值，确认 PASS）→ S8 纯删除后 **421 行** |
| 等价性 V2 | **107/107 PASS**（`_meta/s9_equiv_v2.py`；raft 97/97 定义逐字节、tcp 144/144 定义逐 token） |
| 静态门禁 | `verify_dir1.sh --static-only` **PASS 6/0**；`verify_phase6.sh --static-only` **PASS**；`check_layers.sh` **PASS**；`lint_docs.py` **PASS（93 文件）** |
| Linux 全量 CI | **跑完 19 阶段/65 target；RESULT: FAILED，唯一 FAIL 阶段 = format（14 个既有欠账）**（见 §8） |
| Windows | **65/65 target 构建 RC=0**；519 例 459 PASS / 0 断言失败 / 59 SKIP / **1 平台边界失败**（见 §9） |
| 回滚 | `bash artifacts/rollback/P1_S8S9_20261202/_meta/rollback.sh --yes`（还原 12 文件 + 删除新增 50 报告；需 reconfigure） |

---

## 1. 依据与边界

- **上游依据**：`docs/整合/_drafts/49b_readability_p1.md` §3.10（S8：format 收尾 + CMake 整理 + 等价性 V2）
  与 §3.11（S9：文档/脚本联动 + 全量验证）；任务书：P1-S8/S9 收尾与全量验证。
- **S8 边界**：只做 ① CMake 源列表分组/注释/核对；② 删除死 `using`（纯删除）；③ format 复核（不改函数体）。
  **不动**任何函数体、不改 `ci.sh`/`verify_*.sh`/`format_baseline.txt`、不新增/删除 target。
- **S9 边界**：**不改** wire 帧格式/常量、disk 25 文件字节布局、61 条兼容 API、测试目标与测试代码；
  历史文档（`docs/整合/11–31`、`docs/interview/`、`docs/bustub-replication-p0-p5-guide-zh.md` 等）保留写作时点快照，
  只在索引/地图处统一声明"旧行号以去向表为准"。
- **既有失败不强行修**：`format_check.sh` ratchet 的 14 个红文件为 P1-4 时代基线漂移（P1-S0/S1/S2/S3/S7 均记录为"既有红"），
  本次不把它们登记为 debt（49b §3.10.2 禁止），也不格式化两个"零 diff"冻结头文件（会破坏 P1 硬不变量）。

---

## 2. 改动面

| 文件 | before | after | 变化 |
|---|---|---|---|
| `src/replication/raft_node.cpp` | 425 行 / `32483bd0…` | **421 行 / `703974a6…`** | **−4 行纯删除**（2 个 hunk：include 1 行 + 注释/using 连续 3 行） |
| `src/replication/CMakeLists.txt` | 123 行 / `20cfa1e8…` | **135 行 / `c01b34c4…`** | +26 / −14 行（分组注释 + 重排；源集合不变） |
| `docs/代码阅读地图.md` | 94 行 / `faf03398…` | **119 行 / `248e6f9f…`** | 全量刷新锚点 + 新增 §0 去向表 |
| `README.md` | 244 行 / `c2a770ed…` | **248 行 / `d8933234…`** | 64→65 target、大文件分段表重写、P1 报告链接 |
| `scripts/run_project_step_by_step.py` | 617 行 / `673be5bc…` | **620 行 / `45263187…`** | `DEBUG_VIEWS` 38 条锚点改指新文件/新 token + 2 条历史失效锚点修正 |
| `docs/整合/36_系统总体结构.md` | 678 行 / `96d70ad9…` | **703 行 / `1ef74e45…`** | §13 文件地图拆成 Raft 层 / tcp 层两表 |
| `docs/整合/_drafts/48b_readme_code_map.md` | 665 行 / `a8751002…` | **675 行 / `3596d435…`** | §3 主表/刷新命令/旁路/提示刷新到 P1 后 |
| `docs/整合/49_代码可读性重构计划.md` | 301 行 / `91d257da…` | **327 行 / `c21dd15e…`** | 新增 §0.0 执行状态回填 + 验收对照 |
| `docs/整合/00_总纲.md` | 226 行 / `e30eef3d…` | **240 行 / `5843353b…`** | P1 回填段 + P1 口径 + 64→65 target |
| `docs/整合/48_展示收口方案.md` | 241 行 / `56e5aef3…` | **246 行 / `8224f66a…`** | §3 阅读地图加 P1 回填与数据流新文件 |
| `docs/README.md` | 54 行 / `d4ae5f19…` | **62 行 / `a1a742bd…`** | 阅读入口 + 历史文档行号口径声明 |
| `docs/整合/50_P1代码拆分完成报告.md` | — | **254 行 / `1e920bbb…`** | **新增**：P1 整体完成报告 |

> 改动面清单与 after 哈希：[`_meta/evidence/change_table.tsv`](_meta/evidence/change_table.tsv)、
> [`_meta/after_files.sha256.tsv`](_meta/after_files.sha256.tsv)；逐文件 diff：
> [`_meta/evidence/raft_node.diff`](_meta/evidence/raft_node.diff)、[`_meta/evidence/cmake.diff`](_meta/evidence/cmake.diff)。

### 2.1 S8 的 `raft_node.cpp` 是"纯删除"

```diff
-#include "replication/raft_node_internal.h"
...
-// P1-S4（49b §3.6）：InvokeTestHook 模板移入 raft_node_internal.h；
-// 显式 using 保持其余 12 处调用点逐字不变。
-using raft_internal::InvokeTestHook;
```

- 425 − 4 = 421 行；`diff -u` 只有 2 个 hunk、4 行删除、0 行新增/改写；插回 4 行可逐字节还原（等价性 V2 D1/D2/D4）。
- 全树 `InvokeTestHook` 调用点仍为 14 处（`raft_apply` 2 + `raft_replication` 9 + `raft_snapshot` 3），不丢不重（V2 A 组）。
- `raft_node_internal.h` 本身保留（`raft_apply.cpp` / `raft_replication.cpp` / `raft_snapshot.cpp` 仍在用），S4 的 CMake 注释不失效。

### 2.2 S8 的 CMake 分组与核对

- 四组顺序：① raft 层（`raft_node.cpp` + 6 个 `raft_*.cpp`）→ ② tcp/服务端层（`tcp_transport.cpp`、
  `replica_server.cpp`、`replica_server_serve.cpp`、`wire_codec.cpp`）→ ③ 平台层（`${BUSTUB_SOCKET_SOURCES}`）
  → ④ 既有模块（WAL/快照/存储/可观测等）。
- 核对脚本 [`_meta/verify_cmake_sources.py`](_meta/verify_cmake_sources.py)：**PASS 20/20** —
  双平台分支均满足 `ls src/replication/*.cpp`（42）− 3 个有意排除项 − 另一平台分支 = 源列表（38 项）；
  11 个 P1 新 `.cpp` 全部在列表/平台变量内；4 个内部头存在；分组顺序 raft < tcp < platform < rest。

---

## 3. S9：文档/脚本锚点联动（49b §3.11）

### 3.1 `scripts/run_project_step_by_step.py` DEBUG_VIEWS（38 条）

| 类别 | 修正 |
|---|---|
| 服务端（原指 `tcp_transport.cpp`） | `ReplicaServer::Start` → `replica_server.cpp`；`ServeConnection` → `replica_server_serve.cpp`；`SetMetrics` → `replica_server.cpp` |
| raft（原指旧大文件） | `RaftLoop` / `StartElection` / `Vote` → `raft_election.cpp`；`Propose` / `ReplicateOnce` / `AdvanceCommitLocked` → `raft_replication.cpp`；`ApplyCommitted` → `raft_apply.cpp`；`Query` → `raft_read.cpp`；`RecoverFromWal` / `CompactWal` → `raft_recovery.cpp`；`TakeSnapshot` → `snapshot_service.cpp` |
| 历史失效锚点（顺带修正） | 根 `CMakeLists.txt` 的 `add_library(`（不存在）→ `project(BusTub`；`WalLog::Scan()`（不存在）→ `WalLog::ScanDirectory` |
| 保持不变 | 客户端 RPC 仍指 `tcp_transport.cpp`（`TcpTransport::Propose/Query/TakeSnapshot`）；CLI/WAL/HTTP/metrics 等非 P1 文件不动 |

校验：[`_meta/verify_debug_views.py`](_meta/verify_debug_views.py) → **PASS 6/6**：
8 个视图、38 条锚点全部文件存在且 token 可定位、0 条残留指向旧大文件的错位锚点、锚点总数不变。

### 3.2 文档锚点

- `docs/代码阅读地图.md`：新增 §0「P1 拆分去向表」（原 `tcp_transport.cpp` → wire/tcp/服务端/平台四类；
  原 `raft_node.cpp` → raft_node 主文件 + 6 个 `raft_*`）；主表 9 行（8 行写主链 + 1 行恢复旁路）；
  §3 刷新命令改指新文件；§5 六条提示重写；§6 历史文档行号声明。
- `docs/整合/36` §13：Raft 层 14 行 + tcp/服务端层 10 行文件表（含行数与职责）。
- `docs/整合/48b`：§3.1/§3.2/§3.4/§3.5 刷新；`docs/整合/49`：§0.0 执行状态回填；`docs/整合/00`：P1 回填段与口径；
  `docs/整合/48`：§3 回填；`docs/README.md`：入口 + 历史文档口径。
- `lint_docs.py`：**PASS（93 个文件）**（链接/围栏/`Func@NNN` 符号引用）。

---

## 4. 等价性 V2（最终态全函数体等价）

脚本 [`_meta/s9_equiv_v2.py`](_meta/s9_equiv_v2.py)，**107/107 PASS**（日志
[`_meta/evidence/s9_equiv_v2.log`](_meta/evidence/s9_equiv_v2.log)）：

| 组 | 检查 | 结果 |
|---|---|---|
| A | **raft 侧**：S0b 格式化基线 `raft_node.cpp`（2148 行）97 个定义实例 vs 当前 7 个 raft 文件（含 `raft_node_internal.h`）：同名函数体**逐字节 + 逐 token** 相等 | **97/97 PASS** |
| B | **tcp 侧**：S0b 基线 `tcp_transport.cpp`（2774 行）144 个定义实例 vs 当前 7 个 tcp/平台文件：逐 token 相等；4 个"内部 `#if/#else` 平台函数"（`SetSocketTimeouts`/`ConnectSocket`/`ShutdownSocket`/`WaitReadable`）按 D3 白名单用"分支重建"比对；`SetNoDelay` 提升为 header `inline`（忽略 `inline` 关键字） | **144/144 PASS** |
| C | 定义总量账：raft 97（96 `RaftNode::` + 1 模板）、tcp 144；拆分后 raft 97 / tcp 148（=144 + 4 平台展开，白名单口径） | PASS |
| D | S8 纯删除：`raft_node.cpp` diff 只有 delete、4 行、插回逐字节还原；CMake 源集合多重集相等 | PASS |
| E | token 账（info）：S0b `raft_node.cpp` 12,350 tokens → 当前 7 文件 12,488（差 138 = 各文件 include/namespace/using 脚手架 − S8 删的 1 行 include） | INFO |

> 结论：**S1–S7 的"函数体逐字搬移"在最终态仍成立**，S8 只做了 4 行纯删除与 CMake 重排，没有引入任何函数体变化。

---

## 5. 构建与静态门禁（2026-12-02 实测）

| 门禁 | 命令 | 结果 |
|---|---|---|
| WSL 构建 | `cmake --build build-linux -j16 --target replicationd raftctl bustub-replica` | **RC=0**（CMake reconfigure 后 `raft_node.cpp.o` 实际重编；[`evidence/s8_build_linux.log`](_meta/evidence/s8_build_linux.log)） |
| CMake 源列表 | `_meta/verify_cmake_sources.py` | **PASS 20/20**（[`evidence/cmake_sources.log`](_meta/evidence/cmake_sources.log)） |
| format（17 文件） | `clang-format 19.1.5 --dry-run --Werror` | **17/17 PASS**（[`evidence/s8_format.log`](_meta/evidence/s8_format.log)） |
| `verify_dir1.sh --static-only` | 61 API / disk 25 / wire / 28 崩溃点 / readyz / CI 接线 | **PASS（6 PASS / 0 FAIL）** |
| `verify_phase6.sh --static-only` | Phase 6 静态门禁 | **PASS（4 checks）** |
| `check_layers.sh` | 分层检查 | **PASS** |
| `lint_docs.py` | 93 个文档 | **PASS** |
| `verify_debug_views.py` | 教学脚本 38 锚点 | **PASS 6/6** |
| `s9_equiv_v2.py` | 最终态等价性 | **PASS 107/107** |
| 最终门禁复验 | [`_meta/final_gates.sh`](_meta/final_gates.sh)（4 门禁 + format 17 文件） | **FINAL GATES: PASS**（日志 `_meta/evidence/final_*.log`） |

---

## 6. format ratchet 的 14 个既有红（非本次引入）

- `bash scripts/linux/format_check.sh`（ratchet 全量）**rc=1**，红名单 14 个：
  `src/include/bustub_replica/{archive_coordinator,replica_app,replica_archive_service,replica_builder,replica_readiness}.h`、
  `src/include/replication/{filesystem_retry,raft_node,readiness,snapshot_archiver,snapshot_store,tcp_transport,wal_archive,wal_log}.h`、
  `src/replication/wal_log.cpp`。
- **与 P1-S1/S7 证据日志逐项相同**（`P1_S1_20261202/_meta/evidence/format_ratchet_full.log`、
  `P1_S7_20261202/_meta/evidence/format_ratchet_full.log` 同一 14 文件；本次仅 `new=11→15` 计数变化，11+4 个 P1 新文件均 clean）。
- **来源**：`format_baseline.txt` 多数行来自 P1-4（2026-11-30），之后这些文件内容漂移未重建基线；P1-S0 报告"本次前 15 → 本次后 14"。
- **本次不修**：① 14 个中含 `raft_node.h` / `tcp_transport.h` 两个"零 diff"冻结头文件，格式化它们会破坏 P1 硬不变量；
  ② 重新登记为 debt 被 49b §3.10.2 明令禁止；③ 属 P2-5b（format 增量治理）。
- 本次**改动/新增的 17 个文件全部 clean**，不在红名单内。

### 6.1 全量 CI 的 format 阶段红 = 既有失败

`ci.sh` 的 `format check` 阶段因此 FAILED（阶段尾部打印同一 14 文件）——这是**既有失败**，不是 S8/S9 引入；
除 format 外的其余阶段结果见 §7。

---

## 7. Linux 全量 CI（65 target / 19 阶段）

- 命令：`bash scripts/linux/ci.sh`（WSL2；RelWithDebInfo；含 ASan/TSan/UBSan/Valgrind/coverage）。
- 起止：`2026-12-02 03:59:22` → `04:36:01`（**duration 2199 s = 36m39s**）；
  退出码 **`ci_rc=1`**（唯一失败 = format 阶段既有红）；汇总 22 行 = **19 个执行阶段 + 3 个附加行**
  （`pitr cli` / `coverage detail` / `coverage gate`）。
- 证据：[`_meta/evidence/linux_ci_full.log`](_meta/evidence/linux_ci_full.log) /
  [`linux_ci_full.rc.txt`](_meta/evidence/linux_ci_full.rc.txt) /
  [`linux_ci_full_summary.txt`](_meta/evidence/linux_ci_full_summary.txt) /
  [`s9_linux_ci.sh`](_meta/s9_linux_ci.sh)。

### 7.1 阶段结果

| 阶段 | 结果 | 说明 |
|---|---|---|
| build / build (pitr cli) | **ok** | 65 target 构建；`bustub-pitr` CLI 构建成功 |
| unit tests（65 target） | **ok** | 65/65 target rc=0，**0 次 flake 重试**（主日志无 `FLAKY-RETRY`）；用例数见 §7.2 |
| layer check / docs check | **ok** | `[layers] ok`；`[docs-lint] ok：93 个文件` |
| **format check** | **FAILED（既有）** | 14 个 P1-4 时代既有欠账文件（§6），非本次引入 |
| p6 static gate / dir1 static gate | **ok** | `verify_phase6.sh --static-only` / `verify_dir1.sh --static-only` |
| crash matrix gate / crash matrix | **ok (28 pts: 25 real + 3 eq) / ok (7 targets)** | 28 崩溃点门禁 + 7 个崩溃矩阵 target 真崩复跑 |
| online backup / p6 pitr e2e | **ok** | `verify_backup.sh` / `bustub-pitr-test` + `pitr_test.py` |
| p4 drills / p5 drills / stress x10 | **ok** | 部署演练 / 故障注入+soak / 2 个协议 target `--gtest_repeat=10 --gtest_shuffle` |
| ASan | **ok** | 65/65 target 运行，0 个 Address/LeakSanitizer marker |
| TSan | **ok (0 races)** | 65/65 target 运行，0 个 `WARNING: ThreadSanitizer` |
| UBSan | **ok** | 65/65 target 运行，0 个 `runtime error:` |
| valgrind | **ok** | `replication_protocol_test` memcheck 0 errors |
| coverage | **PASS** | `src/replication` **84.8%**（8508/10032，门禁 ≥83.7%）；新增文件 **89.5%**（3467/3873，门禁 ≥80%）；`src/bustub_replica` 78.2%（2310/2955）；合并 83.3%（10818/12987） |
| **RESULT** | **FAILED** | 仅 format check 阶段 FAILED（既有欠账）；其余 20 行全部 ok/PASS |

### 7.2 单测用例数（证据补拍）

- CI 的逐 target 日志在 `/tmp`，WSL 会话结束后被清理；随后用**同一 `ci.sh TARGETS` 列表**在
  `build-linux` 上重跑 65 target（`--gtest_brief=1`，不含 sanitizer），逐 target 日志落
  [`_meta/evidence/unit_tests/`](_meta/evidence/unit_tests/)。
- 汇总：[`_meta/evidence/unit_tests/summary.tsv`](_meta/evidence/unit_tests/summary.tsv)；
  合计 **65/65 target rc=0，ran=572、PASS=566、SKIP=6、FAIL=0**（0 个 target 0 用例；
  6 SKIP 分布：`crash_points_test` / `crash_matrix_smoke_test` / `wal_ack_durability_test` /
  `snapshot_atomicity_test` / `install_atomicity_test` / `recovery_e2e_test` 各 1，均为 harness child-only / 平台差异，
  与 P0 口径一致）。

---

## 8. Windows（MinGW 13.2.0 + Ninja，`build/`）

| 项 | 结果 | 证据 |
|---|---|---|
| `cmake --build build -j8`（默认 target + reconfigure） | **RC=0**（`raft_node.cpp.obj` 重编，lib/工具重链接；[`evidence/windows/build_full.log`](_meta/evidence/windows/build_full.log)） | — |
| 65 个测试 target 显式构建（`test/*_test` 是 `EXCLUDE_FROM_ALL`） | **RC=0，65/65**（115 步；[`evidence/windows/build_tests.log`](_meta/evidence/windows/build_tests.log)） | — |
| 65 target 运行 | **519 例：459 PASS / 0 断言失败 / 59 SKIP / 1 平台边界失败**（[`evidence/windows/summary.tsv`](_meta/evidence/windows/summary.tsv)） | 8 个 target 0 用例（POSIX-only，与 P0 口径一致） |

**唯一失败**：`recovery_e2e_test.PitrRestoreToTargetIndexThenQueryAndTerm`（PITR 进程级 e2e）。
- 根因：MinGW `std::system()` 在 Windows 上**无法启动带引号的绝对可执行路径**（最小复现：`"C:/…/bustub-pitr.exe" --help`
  → `The filename, directory name, or volume label syntax is incorrect.` rc=1；去掉引号 rc=0），测试的 `QuoteArg` 给所有参数加双引号；
- 该用例只在 `build/bin/bustub-pitr.exe` 存在时执行（否则 `GTEST_SKIP`）；P0 的 Windows 验证没有构建该 CLI → 当时 SKIP。
  本次 `cmake --build build` 构建了它 → 平台限制暴露。**与 P1 拆分无关**（未改测试代码；失败来自子进程启动，不是断言）。
- 处置：按 S9 约束"不改测试目标"，**不修改测试**；作为已知 Windows 边界记录（README Known issues 已覆盖"Windows 不跑 PITR e2e"口径）。

---

## 9. 风险与回滚

| 风险 | 评估 | 处理 |
|---|---|---|
| S8 删除 `using` 后编译/链接 | 零：`raft_node.cpp` 已无 `InvokeTestHook` 调用点；全树 14 处调用点在其他 3 文件；WSL/Windows 双平台 RC=0 | V2-A + 双平台构建 |
| CMake 重排导致遗漏源 | 零：源集合多重集相等 + 双平台分支核对 + 全量构建 38/38 对象 | `verify_cmake_sources.py` |
| 文档锚点漂移 | 已刷新：38/38 锚点可定位；`lint_docs.py` PASS | `verify_debug_views.py` |
| format 既有红 | 14 个债务未清（非本次引入），CI format 阶段红 | §6；P2-5b |
| 回滚 | 12 文件副本 + `_meta/rollback.sh`；回滚后需 reconfigure（CMake 改动） | [`MANIFEST.md`](MANIFEST.md) |

### 9.1 回滚步骤（`_meta/rollback.sh`）

1. 停构建；
2. 把 `files/` 下 12 个文件按相对路径拷回仓库根；删除 `docs/整合/50_P1代码拆分完成报告.md`；
3. `sha256sum -c SHA256SUMS`（12/12 OK）；
4. `cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo`（源列表变化必须 reconfigure）；
5. `bash scripts/linux/ci.sh --quick` 或代表 target 复验。

---

## 10. 证据索引

- 回滚基线：[`MANIFEST.md`](MANIFEST.md) / [`SHA256SUMS`](SHA256SUMS) / [`FILELIST.tsv`](FILELIST.tsv) / [`_meta/rollback.sh`](_meta/rollback.sh) / [`_meta/after_files.sha256.tsv`](_meta/after_files.sha256.tsv)
- 改动面：[`_meta/evidence/change_table.tsv`](_meta/evidence/change_table.tsv) / [`raft_node.diff`](_meta/evidence/raft_node.diff) / [`cmake.diff`](_meta/evidence/cmake.diff) / [`frozen_files.sha256`](_meta/evidence/frozen_files.sha256)
- S8：[`verify_cmake_sources.py`](_meta/verify_cmake_sources.py) + [`evidence/cmake_sources.log`](_meta/evidence/cmake_sources.log)；[`s8_format.sh`](_meta/s8_format.sh) + [`evidence/s8_format.log`](_meta/evidence/s8_format.log)；[`s8_build.sh`](_meta/s8_build.sh) + [`evidence/s8_build_linux.log`](_meta/evidence/s8_build_linux.log)
- S9：[`verify_debug_views.py`](_meta/verify_debug_views.py) + [`evidence/debug_views.log`](_meta/evidence/debug_views.log)；[`collect_anchors.sh`](_meta/collect_anchors.sh) + [`evidence/anchors_after_s8.log`](_meta/evidence/anchors_after_s8.log) / [`anchors2.log`](_meta/evidence/anchors2.log)
- 等价性 V2：[`s9_equiv_v2.py`](_meta/s9_equiv_v2.py) + [`evidence/s9_equiv_v2.log`](_meta/evidence/s9_equiv_v2.log) + [`v2_raft_defs.tsv`](_meta/evidence/v2_raft_defs.tsv) / [`v2_tcp_defs.tsv`](_meta/evidence/v2_tcp_defs.tsv)
- Linux 全量 CI：[`evidence/linux_ci_full.log`](_meta/evidence/linux_ci_full.log) / [`linux_ci_full.rc.txt`](_meta/evidence/linux_ci_full.rc.txt) / [`linux_ci_full_summary.txt`](_meta/evidence/linux_ci_full_summary.txt) / [`s9_linux_ci.sh`](_meta/s9_linux_ci.sh) / [`rerun_unit_aggregate.sh`](_meta/rerun_unit_aggregate.sh) + [`evidence/unit_tests/`](_meta/evidence/unit_tests/)（65 份逐 target 日志 + `summary.tsv`）
- Windows：[`s9_windows.sh`](_meta/s9_windows.sh) + `_meta/evidence/windows/`（`summary.tsv` / `build_full.log` / `build_tests.log` / 65 份 `*.log`+`*.xml` / `failures_detail.txt` / `zero_case_targets.txt`）
- 最终门禁复验：[`final_gates.sh`](_meta/final_gates.sh) + `_meta/evidence/final_verify_dir1.log` / `final_verify_phase6.log` / `final_check_layers.log` / `final_lint_docs.log` / `final_format_files.log`
- format 既有红对照：[`evidence/diag_format.log`](_meta/evidence/diag_format.log)（基线漂移诊断）+ §6 引用的 S1/S7 日志
- P1 整体报告：[`docs/整合/50_P1代码拆分完成报告.md`](../../../docs/整合/50_P1代码拆分完成报告.md)
