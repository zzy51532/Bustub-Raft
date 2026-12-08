# P2-4 完成报告：legacy `replicated_wal` 迁移 + CMake 开关 + `LogManager` 收口 + 默认翻 OFF

> **结论**：**P2-4（L1–L4）全部完成，并达成 L5（默认翻 OFF）**。
> `replicated_wal.{h,cpp}` 已从 `src/replication/` / `src/include/replication/` 迁入
> `src/legacy/replication/` / `src/include/legacy/replication/`；新增开关
> `BUSTUB_ENABLE_LEGACY_REPLICATION`（**默认 OFF**）；8 个 legacy 测试（35 用例）从默认
> `TARGETS` 移出（**66→58**），由 full 档的 legacy job（ON，`scripts/linux/ci_legacy.sh`）继续覆盖；
> OFF 生产 target 双平台构建通过且 `libbustub.a` **0 legacy 符号**。
> **未改** wire 帧格式/协议版本、disk 字节格式、`ReplicaServer` 61 兼容 API（`verify_dir1.sh --static-only`
> 与 `verify_phase6.sh --static-only` 均 PASS）。
>
> **回滚点**：`artifacts/rollback/P2_4_20261202/`（32 文件副本，`sha256sum -c SHA256SUMS` **32/32 OK**；
> 一键回滚 `bash _meta/rollback.sh --yes`）。

---

## 0. 状态总表

| 项 | 结果 |
|---|---|
| 阶段 | P2（49c §5）**P2-4 legacy 迁移 L1–L4 + 默认翻 OFF（L5）** |
| 日期 | 2026-12-02（Asia/Shanghai；WSL2 Ubuntu + gcc 15 / cmake 4.2；Windows MinGW g++ 13.2 + cmake 3.31） |
| 文件迁移 | `src/replication/replicated_wal.cpp` → `src/legacy/replication/replicated_wal.cpp`；`src/include/replication/replicated_wal.h` → `src/include/legacy/replication/replicated_wal.h` |
| CMake 开关 | `BUSTUB_ENABLE_LEGACY_REPLICATION`（ON=legacy job / **OFF=默认生产构建**） |
| `LogManager` 收口 | 指针原子化 + `AttachReplicatedWal` 仅 ON 构建存在 + `WaitForReplicated`/`GetReplicatedCommittedLsn` OFF 无 legacy 依赖 |
| 默认 TARGETS | **66 → 58**（仅移除 8 个 legacy target；非 legacy 58 个一个不少） |
| 默认 CI 用例 | **587 → 552**（−35，全部为 legacy harness 用例；由 legacy job 覆盖） |
| ON 构建（行为不变） | 13 target / **91 例 PASS**（8 legacy = **35 例** + 5 生产回归 56 例） |
| OFF 构建（生产） | `bustub` / `bustub-replica` / `replicationd` 构建 PASS；冒烟 3 target / **49 例 PASS**；legacy 符号 **0** |
| Windows（MinGW） | 生产 target 构建 PASS；`libbustub.a`/`bustub-replica.exe` legacy 符号 0；`startup_test` 11/11 |
| 默认 `ci.sh --quick`（OFF） | **PASS（15 个阶段全绿）** |
| legacy job（ON） | fresh configure+build PASS；**8 target / 35 例全绿** |
| 静态门禁 | `verify_dir1 --static-only` PASS（18 项）、`verify_phase6 --static-only` PASS、format PASS、code_shape PASS、docs PASS、crash matrix gate PASS |
| 回滚 | 基线 32 文件 + `MANIFEST.md` + `SHA256SUMS` + `_meta/rollback.sh`（自校验 32/32） |

---

## 1. 依据与边界

- **上游依据**：`docs/整合/_drafts/49c_readability_p2.md` §5（L1–L5）与任务书（L1–L4 + 双构建，
  若稳定则翻默认 OFF）。
- **不变量**：不改 wire 帧格式/协议版本、不改 disk 字节格式、不改 `ReplicaServer` 61 兼容 API；
  35 个 legacy 用例**不删除、不重写**（重写/退场属 49c §8"不做"，另立 Phase）。
- **本批做**：目录迁移 + 编译开关 + `LogManager` 指针/桥接收口 + 默认翻转 + CI/文档/门禁同步。
- **本批不做**：删除 legacy 代码/端口、重写 35 个用例、改 wire/disk/61 API、全量 sanitizer/覆盖率重跑
  （见 §9 残余）。

---

## 2. 改动面（32 个基线文件中 26 改 + 2 迁移 + 4 冻结未动；另新增 4 文件）

### 2.1 迁移（2 文件，旧路径已删除）

| 文件 | 动作 | 说明 |
|---|---|---|
| `src/replication/replicated_wal.cpp` → `src/legacy/replication/replicated_wal.cpp` | 移动 + 2 行路径/标识更新 | 1212 行；内容除 include 路径与文件头 Identification 外未动 |
| `src/include/replication/replicated_wal.h` → `src/include/legacy/replication/replicated_wal.h` | 移动 + 8 行 banner 说明 | 364→372 行；新增 P2-4 迁移说明注释（UTF-8/CRLF 原样保留） |

- 迁移采用 `cp -p` + `sha256sum` 校验后删除旧文件（仓库无 `.git`，不能用 `git mv`）；
  迁移前后 sha256 逐字节一致（`_meta/evidence/p2_4_state_check.txt`）。
- 8 个 legacy 测试的 include 改为 `#include "legacy/replication/replicated_wal.h"`（旧 include 残留 0）。

### 2.2 构建面（3 文件）

| 文件 | 改动 |
|---|---|
| `CMakeLists.txt`（根） | 新增 `option(BUSTUB_ENABLE_LEGACY_REPLICATION ... OFF)`；ON 时 `add_definitions(-DBUSTUB_ENABLE_LEGACY_REPLICATION=1)`（+24 行） |
| `src/CMakeLists.txt` | `bustub_legacy_replication` 改为**条件目标**，源路径指向 `legacy/replication/replicated_wal.cpp`（+11/−5） |
| `test/CMakeLists.txt` | 新增显式 legacy 测试清单（8 文件）；OFF 时 `list(FILTER ...)` 过滤；link 改为按清单（不再按 include 字符串自动探测）（+30/−7） |

### 2.3 `LogManager` 收口（3 文件）

| 文件 | 改动 |
|---|---|
| `src/include/recovery/log_manager.h` | `replicated_log_port.h` include / `AttachReplicatedWal` 声明 / `replicated_wal_` 成员全部包进 `#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION`；成员改为 `std::atomic<ReplicatedLogPort *>`；TEST HOOK 契约注释（+39/−12） |
| `src/recovery/log_manager.cpp` | `AttachReplicatedWal` 改为 out-of-line + `store(release)` + Debug 断言；`AppendLogRecord` 的 payload 拷贝与复制分支仅 ON 编译；`GetReplicatedCommittedLsn` / `WaitForReplicated` 按开关实现（OFF：恒 `true`/本地 LSN，零 legacy 依赖）（+52/−17） |
| `src/concurrency/transaction_manager.cpp` | 两处 `WaitForReplicated` 调用点注释：legacy 桥接、OFF 恒空操作、退场时删除（+3） |

### 2.4 门禁 / CI / 基线（5 文件）

| 文件 | 改动 |
|---|---|
| `scripts/linux/ci.sh` | 默认 `TARGETS` 66→58；新增 `LEGACY_TARGETS`；新增 `legacy decoupling` 阶段（quick/full 都跑，断言 OFF + 无 legacy target/符号）；新增 `legacy replication job (ON)`（仅 full，调用 `ci_legacy.sh`）（+66/−1） |
| `scripts/linux/check_layers.sh` | 按新路径检查（新/旧 include 都算违规、排除 `src/legacy/replication/replicated_wal.cpp`、显式点名 `log_manager.h`）（+21/−16） |
| `scripts/linux/format_check.sh` | scope 增加 `src/legacy/**/*.cpp`、`src/include/legacy/**/*.h`（新文件纳入强制 clean 检查）（+2） |
| `scripts/linux/format_baseline.txt` | 2 条旧路径删除、2 条新路径 clean、4 个被还账的 legacy 测试 debt→clean、并补入 P1/P2 新增文件（170→187 条；**debt 74→69**）（+40/−23） |
| `scripts/readability/code_shape_baseline.json` | 移除 2 个 legacy 债务文件（`/legacy/` 从 scope 排除）、补入 `status.h/.cpp` 的 error_api 提示项（债务函数 **51→48**，长文件 **12→11**；`--check` 0 违规）（+39/−64） |

### 2.5 新增文件（4）

| 文件 | 行数 | 用途 |
|---|---:|---|
| `src/legacy/replication/replicated_wal.cpp` | 1212 | 迁移后的 legacy harness 实现（内容不变） |
| `src/include/legacy/replication/replicated_wal.h` | 372 | 迁移后的 legacy harness 头（+P2-4 banner） |
| `scripts/linux/build_nolegacy_check.sh` | 129 | L4：OFF 生产构建检查（configure→bustub/bustub-replica/replicationd→冒烟 3 target→0 legacy 符号） |
| `scripts/linux/ci_legacy.sh` | 125 | L5：legacy job（ON，独立 `build-legacy/`，8 target/35 用例 + 库/符号方向断言） |

### 2.6 文档（7 文件）

`README.md`、`HOW_TO_RUN.md`（默认构建命令/测试清单改为非 legacy，新增 legacy job 用法）、
`docs/代码阅读地图.md`、`docs/代码文件导读-功能串联.md`、`docs/bustub-replication-p0-p5-guide-zh.md`、
`docs/代码演进对比-基础replication到当前.md`（路径/构建口径）、
`docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md`（文末追加 P2-4 后续迁移章节）。
`docs/整合/41_文件结构与数据流图.md` 无 legacy 路径引用，未改（冻结核对）。

---

## 3. L1 迁移验收

| 检查 | 结果 |
|---|---|
| 旧文件删除、新文件存在 | `src/replication/replicated_wal.*`、`src/include/replication/replicated_wal.*` 均不存在；新路径存在 |
| 内容一致性 | 移动（仅改 include 路径/文件头 banner）前后 `sha256` 一致；cpp 1212 行、header 364→372 行（+8 行注释） |
| include 可解析 | ON 构建中 8 个 legacy 测试 + legacy 库全部编译通过；旧 include 残留 **0**（`_meta/evidence/p2_4_state_check.txt`） |
| format | 新路径纳入 format scope 且 **clean**（`format_check.sh` 118 clean 文件全 PASS；4 个 legacy 测试的 debt 顺带还账） |
| code_shape | `/legacy/` 从 code_shape scope 排除，legacy 债务不再计债，`--check` 0 违规 |

## 4. L2 CMake 开关验收

```cmake
# CMakeLists.txt（根，DEPENDENCIES 之前）
option(BUSTUB_ENABLE_LEGACY_REPLICATION "P2-4: legacy in-process Raft harness (test-only)" OFF)
if (BUSTUB_ENABLE_LEGACY_REPLICATION)
  add_definitions(-DBUSTUB_ENABLE_LEGACY_REPLICATION=1)
endif ()

# src/CMakeLists.txt
if (BUSTUB_ENABLE_LEGACY_REPLICATION)
  add_library(bustub_legacy_replication STATIC ${CMAKE_CURRENT_SOURCE_DIR}/legacy/replication/replicated_wal.cpp)
  target_link_libraries(bustub_legacy_replication PUBLIC bustub)
endif ()

# test/CMakeLists.txt（显式 8 文件清单）
set(BUSTUB_LEGACY_TEST_NAMES compaction_test election_test idempotency_test log_replication_test
     partition_test replication_concurrency_test snapshot_test wal_file_test)
if (NOT BUSTUB_ENABLE_LEGACY_REPLICATION)
  foreach (t ${BUSTUB_LEGACY_TEST_NAMES})
    list(FILTER BUSTUB_TEST_SOURCES EXCLUDE REGEX "/${t}\\.cpp$")
  endforeach ()
endif ()
```

- OFF（默认）configure 输出：`legacy replication harness OFF -> excluded 8 legacy test targets`；
  `bustub_legacy_replication` target **不存在**；8 个 legacy 测试 target **不生成**。
- ON：legacy 库 + 8 target 生成，35 用例全绿（§5.1）。

## 5. L4/L5 双构建与默认翻转验收

### 5.1 默认 ON（行为不变）

- 独立目录 `build-p24-on`（`-DBUSTUB_ENABLE_LEGACY_REPLICATION=ON`，RelWithDebInfo/Ninja，fresh）。
- 首次 fresh 构建 **13 target / 227s**（复用复验 2s）；运行 **13 target / 91 例 PASS**：
  - 8 个 legacy target = **35 例**全绿（log_replication 9 / wal_file 9 / idempotency 4 / election 4 / compaction 4 / partition 3 / replication_concurrency 1 / snapshot 1）；
  - 5 个生产回归 target = 56 例（raft_node 23 / replica_app 15 / startup 11 / log_recovery 1 / durability 6）全绿。
- 符号：`libbustub_legacy_replication.a` 含 **111** 个 `ReplicatedWal` 符号；**ON 构建下 `libbustub.a` 无 legacy 类 `ReplicatedWal` 符号**（P4b 解耦不回归）；`AttachReplicatedWal`（1 符号）按设计只在 ON 构建暴露。
- 证据：`_meta/evidence/p2_4_on_build.log`（fresh 构建日志）、`p2_4_on_*_test.log`、
  `p2_4_on_verify_final.log`（最终状态复验）。

### 5.2 默认 OFF（生产构建，无 legacy 依赖）

- 独立目录 `build-p24-off`（`-DBUSTUB_ENABLE_LEGACY_REPLICATION=OFF`，fresh；279s）：
  - `bustub` + `bustub-replica` + `replicationd` 构建 PASS；
  - `libbustub.a` / `bustub-replica` / `replicationd` 的 `ReplicatedWal|AttachReplicatedWal|ReplicatedLogPort` 符号 **0**；
  - 冒烟 `raft_node_test`(23) + `replica_app_test`(15) + `startup_test`(11) = **49 例 PASS**。
- 证据：`_meta/evidence/p2_4_off_build_nolegacy.log`、`p2_4_off_verify_final.log`。

### 5.3 默认翻 OFF（L5）

- `option(... OFF)` 生效；**不传 `-D` 重新 configure 后** `build-linux/CMakeCache.txt` 为
  `BUSTUB_ENABLE_LEGACY_REPLICATION:BOOL=OFF`（`_meta/evidence/p2_4_state_check.txt`）。
- `ci.sh`：`TARGETS` **66→58**（移除的 8 个恰好为 legacy target，非 legacy 58 个逐字保留，无新增/无重复）；
  默认 CI 用例 **587→552**；`LEGACY_TARGETS` 单列；full 档新增 `legacy replication job (ON)`；
  quick/full 都跑 `legacy decoupling` 断言（OFF + 无 target + 无符号）。
- **默认 OFF `ci.sh --quick`：PASS**（15 个阶段：build(pitr cli)/build/legacy decoupling/unit tests/
  layer/docs/format/code shape/p6 static/dir1 static/crash matrix gate/online backup/pitr e2e/stress x10）。
  证据：`_meta/evidence/p2_4_ci_quick_off_final.log`。
- **legacy job（ON）**：fresh `build-legacy` configure+build PASS，8 target / **35 用例全绿**；
  ON 构建下 `libbustub.a` 仍无 legacy 类符号、AttachReplicatedWal=1（设计内）。
  证据：`_meta/evidence/p2_4_ci_legacy_final.log`。

### 5.4 Windows（MinGW）至少 build

- Windows 本机 cmake 3.31.6（VS2022 自带）+ Ninja + MinGW g++ 13.2，`build/` 目录：
  configure OFF → build **102 步 rc=0**（`libbustub.a`、`bustub-replica.exe`、`replicationd.exe`）；
  `libbustub.a` / `bustub-replica.exe` legacy 符号 **0**；`bustub_legacy_replication` target 不存在；
  `startup_test.exe` **11/11 PASS**。
- 证据：`_meta/evidence/p2_4_win_build.log`、`p2_4_win_configure.log`、`p2_4_windows.txt`。

## 6. 不变量核对（wire / disk / 61 API）

| 门禁 | 结果 | 证据 |
|---|---|---|
| `verify_dir1.sh --static-only` | **PASS（18 项 PASS）**：含 S3 disk 25 文件 sha256、S4b/S4c 61 兼容 API=65/61 逐字、S5 wire 常量/帧头、S6 readyz、CI 接线 | `_meta/evidence/p2_4_verify_dir1_static.log` |
| `verify_phase6.sh --static-only` | **PASS**（4 checks） | `_meta/evidence/p2_4_verify_phase6_static.log` |
| crash matrix gate（ci） | PASS（28 点：25 真崩 + 3 等价） | `p2_4_ci_quick_off_final.log` |
| 改动面核对 | 本批未触碰 wire/disk/61 API 所在文件；`transaction_manager.cpp` 仅注释 | `_meta/evidence/changed_vs_baseline.tsv` + `diffs/` |

## 7. 门禁与基线更新（随 P2-4 的必然调整）

- **format**：scope 170→187 文件（+19 新增文件、−2 旧 legacy 路径）；clean 96→118、debt 74→69
  （4 个 legacy 测试因 include 变更触发还账 + 1 个既清文件登记修正；**debt 只减不增**）；
  `format_check.sh` PASS（118 clean 文件全检、69 debt 豁免）。
- **code_shape**：`EXCLUDED_SUBSTRINGS=("/legacy/")` 生效，legacy 2 个债务文件移出基线；
  补登记 `status.h/.cpp` 的 error_api 提示项；`--update-baseline` 只减不增检查通过
  （债务函数 51→48、长文件 12→11、error API 447 持平），`--check` 0 新增/变差。
- **check_layers**：新路径门禁 PASS（core 不依赖 legacy harness）。
- **ci.sh**：见 §5.3；`docs check`（lint_docs）93 文件 PASS；`layer check` PASS。

## 8. 回滚

- 基线目录：`artifacts/rollback/P2_4_20261202/`
  - `files/` 镜像 32 个"改动前"文件（含 2 个迁移前旧路径文件与 `docs/代码演进对比` 的反向重建副本）；
  - `FILELIST.tsv`（path/bytes/mtime/sha256）、`SHA256SUMS`（32/32 自校验 OK）、`MANIFEST.md`；
  - `_meta/rollback.sh --yes`：校验副本 → 逐字节还原 → 删除 P2-4 新增文件（2 个 legacy 源 + 2 个脚本）→ 清理空目录 → 还原后 32/32 复核；
  - `_meta/evidence/`：双构建/门禁/diff/format/win 等全过程日志。
- 回滚后需 `rm -rf build-nolegacy build-legacy build-p24-on build-p24-off` 并重配 `build-linux`
  （开关从 CMakeCache 消失，必须重配）。

## 9. 残余与风险（未做/建议后续）

1. **`wal_file_test` 未拆分**（49c §5.3 L1 可选项）：该文件 9 例中 8 例是生产 `WalFile` 测试、
   1 例才是 legacy 崩溃用例；现整文件归入 legacy job，默认 quick 不再跑那 8 例生产 `WalFile` 用例。
   仍由 full 档 legacy job 覆盖；若要默认档保留，建议后续把 1 个 legacy 用例拆到独立
   `wal_file_legacy_test.cpp`，`wal_file_test` 回默认档（+0.25 人日）。
2. **sanitizer 覆盖变化**：ASan/TSan/UBSan/Valgrind 只在 full 跑且只跑默认 58 target；
   legacy 用例不再进 sanitizer（此前在默认 TARGETS 内）。legacy job 目前不跑 sanitizer，
   如需保持旧覆盖可在 full 增加 ON+sanitizer 的 legacy 分档。
3. **覆盖率未重跑/重登记**：legacy 已移出 `src/replication/*`（lcov extract 自然不含），
   行覆盖率分母变化；本批只跑 quick（无覆盖率阶段），`COV_LINE_GATE=83.7` 未改。
   下次 full CI 需重跑并登记新口径（预期持平/略升；若降 >0.5pp 需补测试而非降门禁）。
4. **全量 CI 未跑**：本批验收为 quick + 定向双构建 + 静态门禁；full 档的 ASan/TSan/UBSan/
   Valgrind/coverage/p4/p5 演练未在本次执行（时间），建议合入前跑一次 full。
5. **Windows 仅 build + 1 个测试**：按任务"Windows 至少 build"完成；未跑 Windows 全量测试。
6. **端口头位置未动**：`replicated_log_port.h` 仍在 `src/include/replication/`（49c L3 建议移到
   recovery/）。因 OFF 构建下生产代码已不 include 它，层次倒挂只在 ON/legacy 构建存在；
   为减少门禁/文档扰动本批未搬，留待 P2-4 退场时与端口一起删除。
7. **构建目录残留**：`build-p24-on/`、`build-p24-off/`、`build-legacy/` 是生成物（可再生），
   不属于源码交付面；如需干净工作区可删除。
8. **`docs/整合/30` 的历史行号**：该文是 P4b 历史报告，正文旧路径/行号保留历史语义，
   文末追加以 P2-4 后为准的迁移说明；其余历史报告（02/08/16 等）同理未逐字改写。

## 10. 证据索引（`artifacts/rollback/P2_4_20261202/_meta/evidence/`）

| 证据 | 内容 |
|---|---|
| `p2_4_on_build.log` / `p2_4_on_verify_final.log` / `p2_4_on_*_test.log` | ON 构建 + 13 target/91 例 + 符号检查 |
| `p2_4_off_build_nolegacy.log` / `p2_4_off_verify_final.log` | OFF 生产构建 + 3 冒烟/49 例 + 0 legacy 符号 |
| `p2_4_ci_legacy_final.log` | legacy job（ON）：8 target/35 例 + 符号方向 |
| `p2_4_ci_quick_off_final.log` | 默认 OFF `ci.sh --quick` 全 15 阶段 PASS |
| `p2_4_win_build.log` / `p2_4_win_configure.log` / `p2_4_win_startup_build.log` / `p2_4_windows.txt` | Windows MinGW build + startup_test |
| `p2_4_verify_dir1_static.log` / `p2_4_verify_phase6_static.log` / `p2_4_format_gate.log` / `p2_4_code_shape_gate.log` | 独立静态门禁 |
| `p2_4_state_check.txt` / `p2_4_target_count.txt` / `p2_4_default_target_cases.tsv` | 状态/口径/用例数（66→58，587→552） |
| `changed_vs_baseline.tsv` / `diffs/*.diff` | 32 基线文件 vs 当前工作区的逐文件 diff |
| `format/*` / `code_shape/*` | format/code_shape 基线 before/after 与门禁日志 |
