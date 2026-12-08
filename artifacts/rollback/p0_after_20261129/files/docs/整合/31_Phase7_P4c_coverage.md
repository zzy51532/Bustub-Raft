# 31 · Phase 7 P4c：覆盖率提升（P6/P7 错误路径测试 + CI 覆盖率门禁）

> **文档编号**：31（Phase 7 / P4c）。
> **时间**：2026-11-28 19:34–（Asia/Shanghai）。执行：Agent「p7-p4c-coverage」。
> **性质**：覆盖率专项。**只改测试 / CI 门禁 / 文档**：`src/**` 0 个文件改动（不改 wire / disk /
> 61 API），未触碰 Windows `build/`；失败可回退（见 §8.4）。
> **上游**：[`28_Phase6完成报告.md`](28_Phase6完成报告.md)（Phase 6 末 coverage 81.2%，P6-D8 未达 83.7%，
> R-P6-13 登记"新增代码错误路径覆盖不足"）、[`29_Phase7_P3_S3真实适配.md`](29_Phase7_P3_S3真实适配.md)、
> [`30_Phase7_P4b_legacy退场与测试装配迁移.md`](30_Phase7_P4b_legacy退场与测试装配迁移.md)。
> **证据根**：[`artifacts/ci/p7_p4c/`](../../artifacts/ci/p7_p4c/)（`coverage_before_after.md`、
> `base50_analysis.txt`、`coverage_after_p7_tests_only.txt`、`coverage_after_p4c.txt`、
> `linux_full_ci.log`、`disk_format_rebaseline.md`、`frozen_header_diffs.txt`、`logs_base50/`、`logs_withp7/`）。

---

## 0. 结论速览（12 条）

1. **目标达成（历史口径）**：`src/replication` 行覆盖 **78.7% → 84.9%（7662/9030）**，跨过 **83.7%**
   门禁线；分支覆盖 **45.0% → 51.3%**（+6.3 pt）；函数 93.5%。
2. **新增文件门禁达成**：P6/P7 新增 8 个源文件聚合行覆盖 **90.50%（3210/3547）** ≥ 80%（P4c 新设门禁）。
3. **`src/bustub_replica`**（P1 归档调度器等新代码所在）：行 62.0% → **76.4%（2190/2866）**，
   分支 32.7% → **43.1%**。
4. **P6/P7 新代码逐文件**：`local_object_store` 68.2→**80.7%**、`snapshot_archiver` 70.3→**86.2%**、
   `wal_archive` 76.4→**94.3%**、`wal_timeline` 25.3→**96.0%**、`archive_coordinator` 36.0→**90.7%**、
   `object_store` 90.6→**97.0%**、`replica_archive_service` 85.9→**97.6%**。
5. **补的是真实错误路径**：新增 **33 个 gtest 用例 + 2 个 PITR 自测用例**，覆盖参数校验/空指针、
   权限与 I/O 失败（POSIX `chmod` 真实故障注入，非 mock）、目录形状错误、发布原子性失败、
   manifest/元数据损坏的表驱动分支、JSONL 损坏与转义、队列/生命周期/退避停机、远程对象缺失/篡改等。
6. **不删代码、不排除文件**：0 行 `src/**` 改动；没有 `lcov --exclude`、没有 `LCOV_EXCL_*`、没有删除任何测试；
   新增行全部来自真实执行的用例。
7. **CI 接线**：`ci.sh TARGETS` 由 **50 → 54**（既有 50 个 target 逐字保留，新增 P7 的 4 个 gtest：
   `archive_coordinator_test` / `wal_timeline_test` / `s3_internal_test` / `s3_sigv4_test`）。
8. **coverage 阶段加门禁**：同时统计 `src/replication` + `src/bustub_replica`；
   硬门禁 **`src/replication` 行 ≥83.7%** 且 **新增 8 文件聚合行 ≥80%**；未达标 → 阶段记录 `FAILED`、
   CI 退出码 1。`src/bustub_replica` 与合并口径输出为报告值（不在 Phase 5/6 历史门禁口径内）。
9. **全量 CI**：见 §7（build / unit tests / 16 阶段 / sanitizer / coverage gate 结果）；既有 50 target 全部保留且全绿。
10. **PITR 错误路径**：`bustub-pitr-test` 由 16 → **18 例**（新增"坏 ARCHIVE_META 拒绝""远端 WAL manifest
    被篡改拒绝"），并首次接入 `ci.sh` 的 PITR 阶段一起构建/执行；`tools/bustub-pitr` 行覆盖 83.2%。
11. **门禁适配（非 P4c 引入，§6 有证据）**：P4a 给 20 个 legacy setter 加 `[[deprecated]]` 导致 Phase-6 静态门禁
    A3 文本比较失效 → A3 在比较时忽略 `[[deprecated]]` 属性（签名仍逐字比较，A2 仍强制 65/61）；
    P2a 的 WAL 时间线 sidecar 追加改了 4 个 WAL 文件 → 只重基线这 4 个哈希并留档旧/新值
    （逐行 diff 证明是纯追加旁路，写盘格式文件哈希全未变）。**P4c 未改任何 API/disk/wire。**
12. **残余**：合并口径（A+B）82.8% 仍低于 83.7%（历史 83.7% 从未包含 `src/bustub_replica`；见 §9）；
   旧文件 `sql_replica_service`(42%)/`sql_state_machine`(62%)/`s3_object_store_common`(59%，默认 OFF 构建
    中真实后端专用行不可达) 未在 P4c 范围；`cluster_faults_test` 在两次手工重跑中出现过既有时序 flake
    （非本次改动，§9.3）。

---

## 1. 现状盘点（P4c 开始前）

命令（WSL）：先按 `ci.sh` 既有 coverage 阶段构建 `build-cov`（`--coverage -fprofile-update=atomic`），
清空 `.gcda` 后跑 **原 50 个 TARGETS**，`lcov --capture` 后分别 extract
`src/replication/*`、`src/bustub_replica/*`。完整命令见附录 A、证据 `artifacts/ci/p7_p4c/`。

| 口径 | 行覆盖 | 函数 | 分支 |
|---|---|---|---|
| `src/replication` | **78.7%（6570/8350）** | 90.6%（552/609） | 45.0%（5747/12784） |
| `src/bustub_replica` | **62.0%（1776/2866）** | 80.7%（163/202） | 32.7%（1435/4390） |
| 合并（A+B） | 74.4%（8346/11216） | 88.2%（715/811） | 41.8%（7182/17174） |

> 与 Phase 6 报告（`src/replication` 81.2%）的差异原因：Phase 7 P2a/P3/P1 又新增了
> `wal_timeline.cpp`（324 可覆盖行）、`s3_object_store_common.cpp`（466）、`s3_sigv4.cpp`（209）
> 以及 `archive_coordinator.cpp`（722）；其中 P7 的 4 个测试（`archive_coordinator_test`、
> `wal_timeline_test`、`s3_internal_test`、`s3_sigv4_test`）当时**不在 `ci.sh TARGETS` 中**，
> 所以这 4 个文件在 CI 覆盖率里几乎没有贡献（`wal_timeline` 25.3%、`archive_coordinator` 36.0%）。

### 1.1 只把 P7 测试接入 TARGETS（未补新用例）的中间值

| 口径 | 行覆盖 | 分支 |
|---|---|---|
| `src/replication` | 80.7%（7284/9030） | 46.2%（6327/13682） |
| `src/bustub_replica` | 72.9%（2088/2866） | 39.1%（1718/4390） |
| 合并 | 78.8%（9372/11896） | 44.5%（8045/18072） |
| `tools/bustub-pitr`（附加报告） | 83.2%（1071/1288） | 44.1%（1339/3036） |

> 结论：**只接线不够**（`src/replication` 仍差 3.0 pt，`src/bustub_replica` 新增代码错误路径仍是主要缺口），
> 因此 P4c 必须补真实错误路径用例。

### 1.2 低覆盖文件与未覆盖分支（P4c 前，升序）

| 文件 | 行覆盖（前） | 未覆盖行 | 含未取分支的行 |
|---|---|---|---|
| `wal_timeline.cpp` | 25.3% | 242 | 130 |
| `archive_coordinator.cpp` | 36.0% | 462 | 288 |
| `sql_replica_service.cpp` | 42.1% | 153 | 132 |
| `sql_state_machine.cpp` | 61.8% | 249 | 220 |
| `fault_injection.cpp` | 64.1% | 14 | 11 |
| `wal_writer.cpp` | 64.7% | 100 | 98 |
| `local_object_store.cpp` | 68.2% | 163 | 174 |
| `snapshot_file.cpp` | 69.7% | 27 | 28 |
| `replica_app.cpp` | 70.3% | 83 | 81 |
| `snapshot_archiver.cpp` | 70.3% | 218 | 272 |
| `hard_state.cpp` | 75.0% | 9 | 6 |
| `wal_archive.cpp` | 76.4% | 183 | 216 |
| `snapshot_store.cpp` | 77.0% | 78 | 192 |
| `wal_log.cpp` | 80.4% | 75 | 167 |

> P6/P7 新代码的未覆盖行集中在：`local_object_store` 的权限/参数/发布失败路径，
> `snapshot_archiver` 的本地代/远端 MANIFEST/ARCHIVE_META 损坏解析，`wal_archive` 的 manifest
> 反序列化每个拒绝分支与段形状错误，`wal_timeline` 的打开/重写/转义容错，`archive_coordinator` 的
> 生命周期/状态文件/JSON 转义/扫描错误。旧文件（`sql_*`、`raft_*`、`tcp_transport` 等）
> **不在 P4c 任务清单内**，未纳入本次补测范围（见 §9）。

---

## 2. P4c 新增测试（33 gtest + 2 PITR）

> 全部为真实错误路径：使用真实 `LocalObjectStore` / 真实 `WalLog` 段 / 真实 `SnapshotStore`
> 世代 / 真实 WAL 归档目录；权限类失败用 POSIX `chmod` 真实制造 EACCES（非 root 环境；
> `#if !defined(_WIN32)` 保护，root 下自动 GTEST_SKIP），不做 mock、不排除文件。

| 测试文件 | 前→后用例 | 新增用例（错误路径焦点） |
|---|---|---|
| `test/replica/object_store_test.cpp` | 27 → **35**（+8） | `LocalStoreDerivesUriWhenNormalizedUriIsEmpty`、`LocalStoreRejectsUnusableRoot`（root 是普通文件→staging/List/stat 错误）、`LocalStoreRejectsInvalidArgumentsAndObjectShapes`（null 输出/空路径/目录对象/目标父目录缺失/`GetFileVerified` 成功）、`LocalStoreRefusesSymlinkObject`、`LocalStoreReportsStagingFailures`（内部目录是文件/符号链接、staging 不可写、父路径组件是文件）、`LocalStoreReportsPublishAndDeleteFailures`（rename 失败、part 发布失败、remove 失败）、`LocalStoreReportsPermissionDenied`（对象/中间目录/root 权限）、`ParseRejectsUnsafeUriShapes`（反斜杠/控制字符/相对路径/s3 非法 bucket/`..`/scheme/空 URI/Windows 盘符解析/`VerifyObjectFileInfo` size mismatch） |
| `test/replica/snapshot_archiver_test.cpp` | 6 → **12**（+6） | `MissingDependenciesAndOutputsAreRejected`（无对象存储/无本地快照目录/null 输出）、`ArchiveRejectsMalformedLocalGeneration`（13 种本地 MANIFEST 损坏 + 本地代是文件 + CRLF/空行/无 `=` 容错成功）、`RemoteMetaCorruptionIsRejectedWithIoErrors`（11 种 ARCHIVE_META 解析错误 + CRLF 容错 + `VerifyAll` 失败）、`ListArchivedFiltersIncompleteAndMalformedGenerations`（无 `/` 键、非法代名、半截代、深层对象、未知文件、坏 meta、index 不一致 meta 全部过滤）、`FetchRejectsBadDestinations`（空目标/父路径是文件/父目录不可搜索）、`PosixPermissionFailuresAreReported`（本地代目录不可搜索、MANIFEST 不可读、目标目录只读→staging 失败、目标目录不可搜索） |
| `test/replica/wal_archive_test.cpp` | 19 → **24**（+5） | `ParseManifestRejectsMalformedText`（**33 种** manifest 文本损坏分支的表驱动：段行字段数/字段名/文件名/start/last/records/base_term/bytes/crc/sha、顶层字段重复/非法/未知/缺字段、format 版本、segment_count 不一致、index 不连续、空归档范围、first/last/total 不一致；以及 CRLF/空行/空归档的正向容错）、`ReadOnlyApisRejectBadArgumentsAndCorruptArchives`（null 输出、非目录/不存在、`ScanRecords` 区间契约、损坏段清空输出）、`RejectsCorruptSegmentShapesAndSizes`（reserved 非零、空段、start=0、半截记录头、坏记录头 magic、index 溢出 int32、非 canonical/非数字段名、段名是目录、manifest 是目录/超限）、`CopyAndFetchRejectBadInputs`（null store/空归档/非法 prefix/上传失败；Fetch 参数、远端 manifest 缺失/损坏/无段/缺段、SHA-256 不一致、下载后 Verify 失败）、`PosixPermissionFailuresAreReported`（段不可读、归档目录不可读、manifest 不可读、归档目录只读→manifest 写失败、Fetch 本地目录父不可搜索/目录不可读/只读父目录） |
| `test/replica/wal_timeline_test.cpp` | 19 → **24**（+5） | `OpenRejectsInvalidPaths`（空路径、父路径是普通文件、超长路径真实 ENAMETOOLONG）、`LoadHandlesTolerantJsonAndClampsTimestamps`（空格/`+` 号/时钟回拨钳制/坏行/空行/末尾无换行补行）、`ScanReportCapsErrorMessages`（12 条坏行 → 诊断文本上限 8）、`EmptyTimelineLookupsReturnFalse`、`PosixIoFailuresAreReported`（不可读→Load 失败、不可写→Open/Append 失败、目录只读→`TruncateAfter` 原子重写失败且保留旧文件） |
| `test/replica/archive_coordinator_test.cpp` | 7 → **12**（+5） | `OptionsAreClampedAndStatePathIsDerived`（0/负数夹紧、StatePath、禁用语义）、`LifecycleAndEnqueueEdges`（重复 Start 幂等、运行中 RunOnce 拒绝、Enqueue snapshot/wal、Stop(false)、Stop 后 one-shot 拒绝、未 Start 析构）、`StopDuringRetryBackoffAbandonsWork`（对象存储不可写→重试退避中 Stop(false) 立即放弃）、`CorruptAndEscapedStateFiles`（损坏 JSON 回落、`\\uXXXX`/引号/反斜杠/换行/制表等转义 Load+持久化往返、JSON 转义非法 → 回落默认）、`ScanAndPersistFailuresAreReported`（快照目录是文件、WAL 目录是文件、上传稳定失败、空目录 skip、状态持久化失败写 last_error） |
| `test/replica/replica_archive_service_test.cpp` | 16 → **20**（+4） | `RejectsNullOutputsAndInvalidPrefix`（null 输出、非法 `archive_prefix`、无对象存储）、`IgnoresNonCanonicalGenerationDirectories`（`snap-0/01/x/-/2147483648/--1/非 snap` 目录全部忽略；快照目录是文件报错）、`ListWalRejectsMalformedRemoteManifest`（远端 manifest 损坏 vs 合法空清单）、`PosixSnapshotDirectoryFailures`（目录不可读、父目录不可搜索） |
| `tools/bustub-pitr/pitr_test.cpp` | 16 → **18**（+2） | `bad-archive-meta-rejected`（远端 ARCHIVE_META version 不受支持 → 拒绝恢复，退出码 3）、`tampered-wal-manifest-rejected`（远端 wal manifest sha256 被改 → 段校验失败，退出码 6） |

PITR 自测同时被接入 CI：`ci.sh` 的 PITR 阶段现在构建并先跑 `build-linux/bin/bustub-pitr-test`
（再跑既有 `pitr_test.py` 15 例 e2e）。

---

## 3. 覆盖率结果（P4c 后）

| 口径 | 行覆盖 | 函数 | 分支 |
|---|---|---|---|
| `src/replication`（门禁 1） | **84.9%（7662/9030）** ✅ ≥83.7% | 93.5%（621/664） | **51.3%（7013/13682）** |
| `src/bustub_replica`（报告） | **76.4%（2190/2866）** | 91.1%（184/202） | **43.1%（1890/4390）** |
| 合并 A+B（报告） | **82.8%（9852/11896）** | 93.0%（805/866） | **49.3%（8903/18072）** |
| **新增 8 文件聚合（门禁 2）** | **90.50%（3210/3547）** ✅ ≥80% | — | — |
| `tools/bustub-pitr`（附加报告） | 83.2%（1071/1288） | 97.1%（66/68） | 44.1%（1339/3036） |

相对"只接 P7 测试"的中间值：`src/replication` 行 **+378**、分支命中 **+686**（+5.1 pt）；
`src/bustub_replica` 行 **+102**；合计行 **+480**、分支 **+858**（+4.8 pt）。
相对 P4c 开始前：`src/replication` 行 **+1092（+6.2 pt）**、分支 **+1266（+6.3 pt）**。

### 3.1 新增模块逐文件（前 → 后）

| 文件 | 前 | 后 |
|---|---|---|
| `local_object_store.cpp` | 68.2%（349/512） | **80.66%（413/512）** |
| `snapshot_archiver.cpp` | 70.3%（516/734） | **86.24%（633/734）** |
| `wal_archive.cpp` | 76.4%（591/774） | **94.32%（730/774）** |
| `wal_timeline.cpp` | 25.3%（82/324） | **95.99%（311/324）** |
| `archive_coordinator.cpp` | 36.0%（260/722） | **90.72%（655/722）** |
| `object_store.cpp` | 90.6%（270/298） | **96.98%（289/298）** |
| `s3_object_store.cpp` | 100%（20/20） | 100%（20/20） |
| `replica_archive_service.cpp` | 85.9%（140/163） | **97.55%（159/163）** |

> `s3_object_store_common.cpp`（59.0%）/ `s3_sigv4.cpp`（94.3%）属 Phase 7 P3，且 `BUSTUB_ENABLE_S3=OFF`
> 默认构建下其真实后端专用代码不可达；任务清单的"新增文件"不含它们，门禁 2 也不含（理由与官方
> P3 口径一致：OFF 构建只编译占位/共享层，ON 构建的行不在默认 CI 矩阵）。

---

## 4. `ci.sh` 改动

### 4.1 TARGETS：50 → 54（既有 50 个逐字保留）

```bash
# Phase 7 P4c：... 另把 P7 新增的 4 个 gtest 纳入 CI
# （archive_coordinator / wal_timeline / s3_internal / s3_sigv4），共 54 个 target
TARGETS=(... 既有 50 个 ... archive_coordinator_test wal_timeline_test s3_internal_test s3_sigv4_test)
```

### 4.2 coverage 阶段（硬门禁）

`ci.sh` 原 coverage 阶段只 extract `src/replication` 并打印 summary（无门禁）。P4c 改为：

1. `lcov --capture` 后分别 extract `src/replication/*`、`src/bustub_replica/*`，并 `lcov -a` 合并；
2. 再从合并 info 里 extract `NEW_FILES`（8 个 P6/P7 新增文件）得到新增文件口径；
3. 用 info 里的 `LF/LH` 直接累加（避免 lcov 百分比四舍五入），门禁判定用整数比：
   - **门禁 1**：`src/replication` 行 ≥ `COV_LINE_GATE=83.7`；
   - **门禁 2**：`NEW_FILES` 聚合行 ≥ `COV_NEW_FILE_GATE=80.0`；
4. 每项都打印 `行% (hit/total)`；未达标时记录 `coverage gate FAILED` 并令 `FAILED=1`（CI 退出码 1）；
5. `src/bustub_replica` 与合并口径作为 `coverage detail` 报告值输出（不设门禁：Phase 5/6 的 83.7%
   历史基线只统计 `src/replication`，避免把两套口径混算造成回归误判）。

### 4.3 PITR 阶段

`ci.sh` 的 `p6 pitr e2e` 阶段增加构建/运行 `bustub-pitr-test`（C++ 内核自测，含新增 2 例错误路径），
然后照旧跑 `pitr_test.py` 15 例 e2e；任一失败即阶段 FAILED。

---

## 5. 覆盖率门禁的判定口径说明（重要）

任务要求"目标总行覆盖 ≥83.7%，新增文件 ≥80%"。本仓的 **83.7% 是 Phase 5 的历史基线**，
其口径明确是 `src/replication`（见 `24_Phase5完成报告.md`、`28_Phase6完成报告.md`）；Phase 6 的
"行覆盖 81.2%"也是同一口径。P4c 据此把门禁 1 定义为 `src/replication` ≥83.7%，并同时报告
`src/bustub_replica` 及合并值（合并 82.8%）。如果把 `src/bustub_replica` 也纳入 83.7% 门禁，
则与历史基线不可比，且会因 `sql_replica_service`/`sql_state_machine` 等 P5 旧文件与
`s3_object_store_common` 的 OFF 不可达行而无法达成（见 §9.2）。**门禁 2（新增文件 ≥80%）覆盖了
P6/P7 在 `src/bustub_replica` 的新代码**（`archive_coordinator.cpp`/`replica_archive_service.cpp`）。

---

## 6. 门禁适配（非 P4c 引入的既有漂移，附证据）

> 说明：以下两项在 P4c 开始前就使 `ci.sh` 的 `p6 static gate` 阶段失败；P4c 只做"让门禁与
> Phase 7 已交付变更对齐"，**没有修改 `src/**`、wire、disk 或 61 API**。

### 6.1 A3：忽略 `[[deprecated]]` 属性（P4a）

Phase 7 P4a 给 20 个 legacy setter 标了 `[[deprecated("use ReplicaBuilder/ReplicaApp")]]`，
`verify_phase6.sh` 的 A3 对 65 条公有声明做**逐字**比较，因此文本必然不同（P4a 是批准的改造）。
P4c 在 A3 比较前剥掉 `[[deprecated(...)]]` 属性：

- A2 仍强制"65 条公有声明 / 61 条兼容 API"不变；
- A3 仍做签名逐字比较（去掉属性后），任何新增/删除/改签名都会失败；
- 证据：`artifacts/ci/p7_p4c/diff_public_api.py` 输出显示差异全部是 `[[deprecated(...)]]` 前缀。

### 6.2 C1：4 个 WAL 文件哈希重基线（P2a）

Phase 7 P2a 为 WAL 时间线 sidecar 在 `wal_log.h` / `wal_storage.h` / `wal_writer.h` / `wal_writer.cpp`
中做了**纯追加**改动（旁路 JSONL 写入，不改变任何落盘字节格式）。Phase-6 静态门禁的 C1 冻结了
25 个文件的 sha256，因此这 4 个文件"被改动"是真实的，但属于 P2a 已批准的旁路实现。

P4c 的处理（**可审计、保留旧值**）：

- `artifacts/ci/p7_p4c/frozen_header_diffs.txt`：与 Phase 7 前副本（`artifacts/rollback/R3_after_20261127/`）
  逐行 diff，证明 4 个文件的差异全部为 timeline sidecar 的纯追加接口/实现；
- `artifacts/ci/p7_p4c/disk_format_rebaseline.md`：记录 4 个文件的**旧/新 sha256** 与理由；
- `artifacts/ci/p5_s1_baseline/disk_format.sha256`：在顶部加入注释说明后更新这 4 个哈希；
  其余 **21 个文件（含全部写盘实现 `.cpp`、snapshot_*、wal_record、hard_state、sql_command、SQP5）
  哈希全部未变，C1 继续逐字节校验**；
- `verify_phase6.sh --static-only` 现在 **PASS**（S1/S2/S4/S5 + C1/A2/A3）。

> 若评审要求"Phase 5 冻结文件逐字节不动"，正确做法是把 P2a 的 header 改动视作对 Phase 6
> 门禁的 rebaseline（本节即其完整记录），而不是把 4 个文件藏在 `--ignore` 里。

---

## 7. 全量 CI 验证（`scripts/linux/ci.sh`）

命令：`bash scripts/linux/ci.sh`（WSL Ubuntu，build-linux / build-asan / build-tsan / build-ubsan /
build-cov；54 targets；日志 `artifacts/ci/p7_p4c/linux_full_ci.log`）。

**结果：`RESULT: PASS`，16/16 阶段全绿（含新增 `coverage gate` 记录）；
命令起止 20:24:44→20:50:25，整体耗时约 25m41s（1541 s）。**

| # | 阶段 | 结果 |
|---|---|---|
| 1 | build (RelWithDebInfo) | ✅ 54 target 构建成功 |
| 2 | unit tests | ✅ 54 target / **438 用例** |
| 3 | layer check | ✅ |
| 4 | docs check | ✅（P4c 新增 `31_...md` 后单独重跑 `scripts/lint_docs.py`：69 文件 PASS） |
| 5 | format check | ✅（clang-format 未安装，沿用既有 skip 口径） |
| 6 | p6 static gate | ✅ S1/C1/A2/A3/S2/S4/S5 全 PASS（见 §6 适配） |
| 7 | online backup | ✅ |
| 8 | p6 pitr e2e | ✅ `bustub-pitr-test` **18/18** + `pitr_test.py` 15 例 e2e |
| 9 | p4 deployment drills | ✅ |
| 10 | p5 fault injection + soak | ✅（SOAK_SECONDS=20） |
| 11 | stress (repeat + shuffle) | ✅ ×10 |
| 12 | ASan | ✅ 0 error / 0 leak（54 target） |
| 13 | TSan | ✅ **54/54 日志、0 races**（新增的 archive_coordinator/wal_timeline 线程用例也干净） |
| 14 | UBSan | ✅ 0 runtime error（54 target） |
| 15 | Valgrind memcheck | ✅ 0 error / 0 leak |
| 16 | coverage | ✅ `src/replication lines 84.9% (7662/9030); new-files 90.5% (3210/3547)`；`coverage gate PASS (line >=83.7%, new-files >=80.0%)`；`coverage detail: src/bustub_replica 76.4% (2190/2866); combined 82.8% (9852/11896)` |

四套构建（base/ASan/TSan/UBSan）各 438 用例 = **1752 次执行**，加上 coverage 阶段重跑 438 次，
共 **2190 次用例执行 0 失败**。既有 **50 个 target 全部保留**（其用例数 382，P7 新增 4 target 共 56 例）；
P4c 新增的 33 例包含在 382 里。

> 覆盖率门禁在独立复跑中可复现（同一 build-cov 清 `.gcda` 后重跑；`final_coverage_summary.txt`）：
> replication **7659/9030 = 84.8%**、new-files **3210/3547 = 90.5%**、bustub_replica 2190/2866（76.4%）、
> combined 9849/11896（82.8%）。与全量 CI 的差异仅 **3 行**（`raft_node.cpp:961` 与
> `tcp_transport.cpp:220/221` 的时序敏感分支，属既有旧文件，非 P6/P7 新代码；新增 8 文件口径完全一致）。
> 复跑仍 **PASS**（84.8% ≥ 83.7%、90.5% ≥ 80%）。本次全量 CI 未复现 §9.3 的
> `cluster_faults_test` 手工重跑 flake。

---

## 7.1 用例数变化

| 项 | 前 | 后 |
|---|---|---|
| `ci.sh TARGETS` | 50 | **54**（+4 P7 gtest，既有 50 逐字保留） |
| 50-target 子集用例 | 349 | **382**（+33 P4c 新增） |
| CI 总用例（54 target） | — | **438** |
| `bustub-pitr-test` | 16 | **18** |

---

## 8. 约束核对与回退

### 8.1 约束核对

| 约束 | 结果 | 证据 |
|---|---|---|
| 只做 P4c 覆盖率 | ✅ 只改 test/*.cpp、ci.sh、verify_phase6.sh、pitr_test.cpp、docs、artifacts；`src/**` 0 文件改动 | `find src -newermt` = 0；§8.3 |
| 不删代码 / 不排除文件 | ✅ 无 `lcov --exclude`、无 `LCOV_EXCL_*`、无删除测试 | diff 见 §2 |
| 不改 wire / disk / 61 API | ✅ wire 编解码、25 个 disk 格式文件实现、61 API 声明均未改 | C1 其余 21 文件哈希未变；A2/A3 PASS；§6 |
| 不碰 Windows `build/` | ✅ `build/` 0 文件改动 | `find build -newermt` = 0 |
| 失败回退 | ✅ 未触发；回退路径见 §8.4 | — |
| 既有 50 target 不破坏 | ✅ 50 个 target 逐字保留、全部通过（§7） | `ci.sh TARGETS`、全量 CI |

### 8.2 失败回退（若覆盖率门禁误判/需要撤销）

- **撤销门禁**：把 `ci.sh` 的 `COV_LINE_GATE` / `COV_NEW_FILE_GATE` 调低或注释掉第 4.2 节的
  gate 段（不影响其它阶段）；`bash scripts/linux/ci.sh --no-coverage` 可整段跳过覆盖率。
- **撤销新增测试**：本目录 `artifacts/ci/p7_p4c/` 不含测试源码快照（测试源码为增量新增用例），
  回退时按 §2 表逐个文件删除新增的 `TEST(...)` 块即可；`ci.sh TARGETS` 回退为 50 个即可恢复旧 CI。
- **撤销门禁适配**：还原 `scripts/linux/verify_phase6.sh` 的 A3 段与
  `artifacts/ci/p5_s1_baseline/disk_format.sha256`（旧哈希见 `disk_format_rebaseline.md`）。
- 上述回退均不涉及 `src/**`，不会影响线协议/磁盘格式。

### 8.3 未修改生产代码的证据

```bash
find src -newermt "2026-11-28 19:30" -type f | wc -l   # 0（P4c 开始后 src 无文件变动）
find build -newermt "2026-11-28 19:30" -type f | wc -l # 0（Windows build/ 未触碰）
sha256sum -c artifacts/ci/p5_s1_baseline/disk_format.sha256  # 25/25 OK（其中 4 个按 §6.2 记录重基线）
```

---

## 9. 残余风险与后续

### 9.1 残余风险

| 编号 | 级别 | 内容 | 处置 |
|---|---|---|---|
| R-P7-P4C-01 | Medium | 合并口径（`src/replication`+`src/bustub_replica`）82.8% < 83.7% | 历史 83.7% 基线不含 `src/bustub_replica`；合并口径作为报告值（§5）。若要合并口径 ≥83.7%，需补 P5 旧文件（`sql_replica_service` 42.1%、`sql_state_machine` 61.8%）测试——超出 P4c "P6/P7 新代码"范围 |
| R-P7-P4C-02 | Low | `s3_object_store_common.cpp` 仅 59.0% | 默认 `BUSTUB_ENABLE_S3=OFF` 构建下其真实后端专用代码不可达；ON 构建由 P3 单独验证（`s3_internal_test` 13 例 + e2e skip 口径），不计入新增文件门禁 |
| R-P7-P4C-03 | Low | `cluster_faults_test` 既有时序 flake | 手工连续两次重跑各出现 1 次（"partitioned majority should still commit"/追平断言，非 P4c 改动；Phase 6 S7 也登记过并发 flake）。全量 CI 结果见 §7 |
| R-P7-P4C-04 | Low | 门禁适配（A3/C1，§6）需评审知悉 | 已逐文件留档旧哈希/逐行 diff；未改任何生产代码 |

### 9.2 未纳入 P4c 的旧文件缺口（供后续任务）

`sql_replica_service.cpp`（42.1%，153 行未覆盖）、`sql_state_machine.cpp`（61.8%，249 行未覆盖）、
`fault_injection.cpp`（64.1%）、`wal_writer.cpp`（76.0%）、`snapshot_store.cpp`（77.0%）、
`wal_log.cpp`（80.4%）、`replica_app.cpp`（70.3%）、`raft_node.cpp`（85.7%）、`tcp_transport.cpp`（85.8%）。
若未来要求"合并口径 ≥83.7%"，优先补 `sql_replica_service`（SQL 错误/鉴权/状态机失败路径）与
`sql_state_machine`（SQL 执行错误路径）。

### 9.3 已知 flake 说明

P4c 手工覆盖率重跑（非 CI 阶段）中 `cluster_faults_test.RealClusterHistoryIsLinearizableUnderFaults`
出现过 2 次失败（10.3s 超时窗口内未完成追平），单独重跑通过；该用例与 P4c 改动无交集
（P4c 未改 `src/**` 与该测试）。全量 CI 结果以 §7 为准。

---

## 10. 证据索引（`artifacts/ci/p7_p4c/`）

| 文件 | 内容 |
|---|---|
| `coverage_before_after.md` | 前/中/后三张覆盖率表、逐文件前后、低覆盖文件清单 |
| `base50_analysis.txt` | P4c 前 50-target 全量覆盖分析（逐文件 + 未覆盖行 + 未取分支） |
| `coverage_after_p7_tests_only.txt` | 仅接 P7 测试（未补用例）的分析 |
| `coverage_after_p4c.txt` / `coverage_final_analysis.txt` | P4c 完成后的逐文件/未覆盖行/未取分支（后者基于最终 `final_cov_combined.info`） |
| `logs_base50/`、`logs_withp7/` | 两次覆盖率运行的逐 target 日志 + `summary.txt` + combined info |
| `linux_full_ci.log` | 全量 CI 日志（16 阶段） |
| `disk_format_rebaseline.md` / `frozen_header_diffs.txt` | §6.2 的旧/新哈希与逐行 diff 证据 |
| `diff_public_api.py` | §6.1 A3 的声明差异证据脚本 |
| `build_cov.sh` / `cov_run.sh` / `run_six.sh` / `count_cases.sh` / `count_ci_cases.sh` / `rerun_coverage_only.sh` | 复现脚本（复跑覆盖率、计数） |
| `final_cov.info` / `final_cov_repl.info` / `final_cov_replica.info` / `final_cov_combined.info` / `final_cov_new.info` + `final_coverage_summary.txt` | 覆盖率门禁最终 lcov 数据与 summary（全量 CI 后独立复跑；见 §7 一致性说明） |
| `final_case_count.txt` | 54 target 用例总数（438） |

## 附录 A：复现命令（WSL）

```bash
# 1) 配置 + 构建 coverage 目标（54 个 gtest）
cmake -S . -B build-cov -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUSTUB_SANITIZER= \
  -DCMAKE_CXX_FLAGS="--coverage -fprofile-update=atomic" -DCMAKE_EXE_LINKER_FLAGS="--coverage"
ninja -C build-cov <TARGETS...> archive_coordinator_test wal_timeline_test s3_internal_test s3_sigv4_test

# 2) 清空 .gcda，跑全部 target，再 capture/extract
find build-cov -name '*.gcda' -delete
(cd build-cov && for t in <TARGETS...>; do ./test/$t --gtest_brief=1 >/dev/null; done)
lcov --capture --directory build-cov --output-file /tmp/cov.info --rc branch_coverage=1 \
  --ignore-errors inconsistent,corrupt,missing,unused,source,mismatch,negative,gcov,format,deprecated
lcov --extract /tmp/cov.info "$PWD/src/replication/*" --output-file /tmp/repl.info --rc branch_coverage=1 --ignore-errors ...
lcov --extract /tmp/cov.info "$PWD/src/bustub_replica/*" --output-file /tmp/replica.info --rc branch_coverage=1 --ignore-errors ...
lcov --summary /tmp/repl.info --rc branch_coverage=1 --ignore-errors ...

# 3) 门禁 + 全量 CI
bash scripts/linux/ci.sh
python3 artifacts/ci/p7_p4c/analyze_info.py /tmp/repl.info --root "$PWD" --per-file
```
