# 28 Phase 6 完成报告（对象存储 Port + 旁路归档 + PITR 工具链）

> **文档编号**：28（Phase 6 交付报告 / Gate-DoD 汇总）。
> **时间**：2026-11-28 08:35–10:25 实施（Asia/Shanghai）；S7 全量验证 10:33–11:19（Asia/Shanghai）；`artifacts/ci/p6_s7/SUMMARY.md` 落盘 11:19。
> **范围**：S1 `ObjectStore`/`LocalObjectStore` → S2 `SnapshotArchiver` → S3 WAL 归档（`wal_archive`）→
> S4 PITR P0/P1 修复（Python 工具链）→ S5 配置 / `ReplicaBuilder` / `ReplicaApp` 接入 →
> S6 S3 可选占位 + 门禁/CI 接线 → S7 全量验证 + 文档回填。
> **约束**：本报告只读汇总 + 文档回填；**未修改任何源码 / 测试 / `CMakeLists.txt` / `scripts/` / `build/`**。
> 本次写入范围：`docs/整合/28_Phase6完成报告.md`（新增）、`docs/整合/00_总纲.md`、`11`、`25`、`26`、`27`（回填）。
> **证据根**：`artifacts/ci/p6_s7/`（S7 全量 CI / Windows / e2e / coverage / 源码清单）；
> P0 修复的 before/after 探针在 `%TEMP%\p6_s4_work\evidence\`（非持久）；pre-S6 快照在
> `%TEMP%\p6_s6_backup\`（33 文件 + `MANIFEST.sha256`，非持久）；PITR 原始脚本在 `%TEMP%\p6_s4_backup\`。
> **口径**：本文取代 doc25（计划）、doc26（开工前盘点）、doc27（S6 S3 说明）里的"未开始 / 计划 / 预期"状态；
> `00`/`11`/`25`/`26`/`27` 的回填与本文一致。**Phase 5 终态仍以 [`24_Phase5完成报告.md`](24_Phase5完成报告.md) 为准**，
> Phase 4 以 [`20_Phase4完成报告.md`](20_Phase4完成报告.md) 为准。
> **诚实基线**：S3 **仅编译期占位**（默认 OFF，ON 也只编译占位类），不能声称"支持 S3/OSS"；
> PITR 为 **Python 工具链 + C++ 归档服务 API**，不是独立的 C++ `bustub-pitr` 工具，且**不支持 `--target-time`**；
> 归档服务**无后台自动线程 / 定时器 / CLI 触发点**（只有 `ReplicaApp::ArchiveNow()` 显式 API）；Windows 不跑 PITR e2e。

---

## 0. 结论（先看 12 条）

1. **Phase 6 完成（对象存储"旁路镜像 + 恢复"能力）**：`ObjectStore` Port + `LocalObjectStore`（`file://`）+
   `SnapshotArchiver`（快照代上传/列举/下载/校验）+ `wal_archive`（WAL 归档严格校验/manifest/上传/下载）+
   `ReplicaArchiveService`（快照+WAL 归档编排/列举/Fetch）+ 配置/Builder/App 接入 + PITR Python 工具链修复。
   **数据面零改动**：`SnapshotStore`/`WalLog`/`WalRecord`/`HardState`/`SnapshotFile` 等 **disk 25 文件逐字节不变**，
   `ReplicaServer` **65 条公有声明 / 61 兼容 API 逐字不变**（`verify_phase6.sh` 静态门禁 25/25 + 65/65 PASS）。
2. **门禁 PASS（第 3 轮清洁跑）**：Linux/WSL 全量 CI **16/16 阶段 PASS**、**50 target**；每构建 **353 个 gtest 用例**
   （base/ASan/TSan/UBSan 四构建 = **1412 次用例执行、0 失败**）；TSan **0 race**、ASan **0**、
   UBSan **0 runtime error**、Valgrind **0 error / 0 leak**；PITR e2e **15/15 PASS**。
   **首轮（10:36–10:57）曾出现 1 例并发争用 flake**：`replica_no_setter_after_start_test` watchdog abort
   （与 Windows 50 target 测试/构建并发），隔离 3/3 PASS；首轮证据保留在 `artifacts/ci/p6_s7/run1/`，
   第 2 轮（10:58–11:05，399 s）另出现 **1 例 ASan 阶段时序 flake**（`replication_concurrency_test`
   1 s 选举窗口，非内存错误），隔离 ASan 5/5 + base 3/3 PASS；第 3 轮清洁跑（11:05:56–11:13:06，
   增量 430 s）**16/16 PASS**（详见 §10.1）。
3. **PITR 现状修正（最重要的一条）**：Phase 6 前 `pitr_restore.sh` + `pitr_truncate_wal.py` 在真实格式下**不可用**
   （段头 magic 写成 `WALR`、快照摊平、无 `hard_state`）；Phase 6 已修复 **P0-1 `WLS1` 段头 magic / P0-2 快照
   `snap-<N>/` 布局 / P0-3 `hard_state`（HST1，term 不回退）**，并补 **P1-1 精确 target 断言 / P1-3 段头+记录 CRC
   与段连续性校验**。最终形态是 **Python 工具链**（`pitr_restore.sh` 217 行 + `pitr_truncate_wal.py` 527 行 +
   `pitr_test.py` 1114 行 **15 用例 e2e**），**不是**计划中的 C++ `tools/bustub-pitr`（未交付）。
4. **配置 27 → 28 字段**（只追加 1 个 `archive_prefix`；`object_store_uri` 从 Phase 5 的"非空即 error"改为
   "格式校验 + 合法即启用"）；`bustub-replica` 追加 2 个 flag（`--object-store-uri` / `--archive-prefix`）；
   `replicationd` 解析并校验但**不运行归档服务**（显式 warning，不静默）。
5. **接入边界（必须一起说）**：Builder/App 已接线（`BuildArchiveComponents` + `owned_object_store_` +
   `archive_service_` + `ReplicaApp::ArchiveNow()`）；但**没有后台归档线程、没有 interval、没有 CLI 触发点**
   （`bustub-replica` 的两个 flag 只做配置解析），`replicationd` 明确不归档 → **"自动归档链"未闭环**。
6. **S3 仅占位**：`BUSTUB_ENABLE_S3` 默认 **OFF**；OFF 时 `MakeS3ObjectStore("s3://...")` 返回 `nullptr` +
   `unsupported:`；=1 只编译 `s3-placeholder` 类（所有 I/O 显式 unsupported），**不引入 AWS/curl/openssl SDK、
   不联网、不读凭据**；`MakeObjectStore("s3://...")` 行为不变（仍 `nullptr` + unsupported）。
7. **对象存储指标：未新增**。指标注册集不变（计划 C5 的 +5 个对象存储指标未实施）；
   3 节点 e2e 抓取的 **64 个 serie 名称与 Phase 5 同口径（`p5_s7/e2e_process`）逐名一致**（零差异；SUMMARY §0.11 的"60 → 64"是**不同抓取上下文**——60 名来自无 peer 的 one-shot 抓取，64 名来自 3 节点 e2e；
   Phase 5 自身 e2e 抓取（`p5_s7/e2e_process/metric_names_node0.txt`，01:55）同样是 64 且逐名相同，**非 Phase 6 新增注册**）；
   `SnapshotArchiver`/`ReplicaArchiveService` 是同步服务、无 stats/指标注册。
8. **测试增量**：`ci.sh TARGETS` **46 → 50**（+4 个新 gtest：`object_store_test` 26 例、`snapshot_archiver_test` 6、
   `wal_archive_test` 19、`replica_archive_service_test` 16，合计 **67 例**；`replica_builder_test` 17 → 20）。
   复制层测试文件仍 **50 个**（`test/replica` 18 + `test/recovery` 32）。
9. **Windows**：reconfigure + 重建 **97/97 步、0 error / 0 warning**，**50/50 个 CI test exe 产出**；
   运行 **318 用例（309 passed / 7 skipped / 2 failed）**。复跑分类：`snapshot_archiver_test` 3 轮中 2 轮全绿
   （Windows rename 瞬时 Permission denied，判为 flake）；`replica_sql_e2e_test` 3 轮中仅 1 轮绿（**Windows
   3 节点 SQL e2e 仍不稳定**，非 Phase 6 新代码引入）。PITR e2e 仅 POSIX，Windows 不跑。
10. **覆盖率（行覆盖未达计划门槛，诚实登记）**：`src/replication` **24 个源文件 / 7875 行**，实测
    **行 81.2%（6391/7875）/ 函数 95.0%（531/559）/ 分支 46.4%（5618/12096）**。
    相对 Phase 5（行 83.7% / 函数 93.6% / 分支 51.5%）：**函数覆盖上升，行/分支覆盖被新增 ~2.3k 行
    （local_object_store/snapshot_archiver/wal_archive/s3 占位等）拉低**——按 doc25 P6-D8
    "行覆盖不低于 83.7%" 判定 **未达标**（差 2.5 pt）；新增 4 个 target 67 例全绿，但 Windows 分支/
    错误路径覆盖不足。`src/bustub_replica` 不在 ci.sh 提取范围（单独 extract 见 §10.3 注）。
11. **残余风险不为零**（§12）：无自动归档/归档链未闭环、真实 S3/OSS 不可用、PITR 无对象存储 CLI 入口、
    无 `--target-time`、Python 与 C++ 双实现格式漂移风险、快照 2 代无 retention、无对象存储指标、
    `replicationd` 不归档、Windows e2e flaky、CI 时长超预算（首轮冷构建 1303 s）、**行覆盖 81.2% 未达 83.7% 门槛**、
    **无持久 `artifacts/rollback/p6_*` 回滚快照**。
    → 可以说"Phase 6 对象存储旁路能力 + PITR 本地精确恢复完成 + Linux/WSL 全量验证通过"，
    不能声称"支持 S3/OSS / 自动备份 / 生产级 PITR / 覆盖率不降 / 零 flake / 全平台全绿"。
12. **回滚链**（§13）：无 git 仓库；实际可用回滚点为 `%TEMP%\p6_s6_backup\`（33 文件 + SHA256 清单，
    = pre-S6 树）、`%TEMP%\p6_s4_backup\`（PITR 脚本修改前原文）、`%TEMP%\p6_s4_work\`（P0 before/after 探针）；
    代码回滚点 = **pre-S7 树**（S7 只跑验证/改文档，`source_manifest` 前后一致）。计划中的
    `artifacts/rollback/p6_sN_*` **未落地**，诚实登记为回滚证据缺口。

### 0.1 DoD 门禁（doc25 §0.1 P6-D1–D10）对照

| # | 计划门禁 | 最终结果 | 证据 / 偏差 |
|---|---|---|---|
| P6-D1 | ObjectStore/LocalObjectStore | **PASS** | `object_store_test` **26 例**全绿（URI/key/Put/Get/List/Exists/Delete/原子覆盖/损坏检测/not-found/S3 占位） |
| P6-D2 | SnapshotBackend | **未按 Port 交付** | 计划中的 `SnapshotBackend`/`LocalSnapshotBackend`/`ObjectStoreSnapshotBackend` 未实现；以 `SnapshotArchiver`（直接只读 `SnapshotStore` 目录）+ `ReplicaArchiveService` 编排替代。行为等价性由 6 + 16 例覆盖（偏差登记 §1.5） |
| P6-D3 | WAL 归档 | **PASS** | `wal_archive_test` **19 例**（段头 CRC/记录 CRC/半截段/连续性/`CURRENT` 交叉/manifest 篡改/CopyTo-FetchFrom 往返） |
| P6-D4 | 归档器 | **PASS（形态偏差）** | `archive` 无后台线程、无 `interval=0` 开关、无 `Stop()`；`ReplicaArchiveService::ArchiveNow()` 同步幂等。测试 16 例覆盖幂等/失败不影响主流程语义 |
| P6-D5 | 配置 | **PASS（28 字段，非 31）** | `--check-config` 语义：合法 `file://` 无 error；非法 URI error；`s3://` 语法合法但 Build 阶段 `kObjectStore` fail-fast；旧的 27 字段顺序/默认值不变 |
| P6-D6 | PITR e2e | **PASS（工具形态偏差）** | `pitr_test.py` **15/15**（真实 WLS1 段 + `snap-<N>` 归档 + 恢复节点 query）；**无 `bustub-pitr` / 无 `--target-time`**；对象存储→本地需 C++ `FetchSnapshot/FetchWal`（无 CLI） |
| P6-D7 | 回归 | **PASS** | 50 target 全绿；`verify_p4.sh` / `verify_p5.sh` / `verify_backup.sh` PASS；61 API / disk 25 逐哈希/逐声明不变 |
| P6-D8 | sanitizer/覆盖率 | **部分 PASS** | ASan 0 / TSan 0 race / UBSan 0 / Valgrind 0 error/0 leak（PASS）；**行覆盖 81.2% < Phase 5 的 83.7%，覆盖率门禁未达标**（函数 95.0%↑、分支 46.4%↓，见 §10.3） |
| P6-D9 | Windows | **PASS（带缺口）** | reconfigure + 重建 97/97、0 error/0 warning；**50 exe 全出**；POSIX-only 用例编译掉/`GTEST_SKIP`；PITR e2e 仅 POSIX（诚实登记）；`bustub-pitr --help` 项不适用（无该工具） |
| P6-D10 | 文档/证据 | **PASS** | 本文 + `00`/`11`/`25`/`26`/`27` 回填；`python3 scripts/lint_docs.py` PASS（**66 个文件**）；`artifacts/ci/p6_s7/SUMMARY.md` 落盘 |

---

## 1. 最终形态

### 1.1 新增文件（17 个；相对 Phase 5 最终树）

| # | 文件 | 行数 | 职责 | 证据 |
|---|---|---|---|---|
| 1 | `src/include/replication/object_store.h` | 172 | `ObjectStore` Port、`ObjectInfo`/`ObjectStoreUri`/`ObjectFileInfo`、错误四分类、URI/key 纯函数、工厂 | 静态门禁 S1 |
| 2 | `src/replication/object_store.cpp` | 519 | URI 解析（`file://` POSIX/Windows、裸绝对目录、`s3://`）、key 校验、`MakeObjectStore`、`MakeUnsupportedObjectStore` | `object_store_test` |
| 3 | `src/include/replication/local_object_store.h` | 95 | `LocalObjectStore` 声明（布局/原子发布/流式/CRC） | 静态门禁 S1 |
| 4 | `src/replication/local_object_store.cpp` | 839 | 路径安全（`..`/绝对路径/符号链接逃逸）、tmp→fsync→rename 原子发布、Windows `MoveFileExW` 重试、1 MiB 流式、CRC32/size | 26 例 |
| 5 | `src/include/replication/snapshot_archiver.h` | 223 | 快照代 ⇄ 对象存储：`ArchiveGeneration`/`ListArchived`/`FetchGeneration`/`Verify`/`VerifyAll` + `ARCHIVE_META` 契约 | `snapshot_archiver_test` |
| 6 | `src/replication/snapshot_archiver.cpp` | 1147 | 远端布局 `<prefix>/snapshots/snap-<i>/{MANIFEST,state.bin,ARCHIVE_META}`；上传顺序 state.bin→MANIFEST→ARCHIVE_META；幂等/损坏重传修复 | 6 例 |
| 7 | `src/include/replication/wal_archive.h` | 181 | WAL 归档只读模块：段/记录清单、manifest、`ScanRecords`、`CopyTo`/`FetchFrom`/`ParseManifest` | `wal_archive_test` |
| 8 | `src/replication/wal_archive.cpp` | 1167 | 严格校验（`WLS1` 段头/段头 CRC/记录 CRC/连续性/半截段拒绝）、manifest（含 SHA-256）、原子写、对象存储上传下载 | 19 例（含真实 `WalLog` 段交叉） |
| 9 | `src/include/replication/s3_object_store.h` | 69 | 可选 S3 Adapter：编译开关运行时镜像 + `MakeS3ObjectStore` 契约（**仅占位**） | 静态门禁 S4 |
| 10 | `src/replication/s3_object_store.cpp` | 139 | 默认 unsupported；`BUSTUB_ENABLE_S3=1` 只编译 `S3PlaceholderObjectStore`（全 I/O unsupported） | `object_store_test` 2 例 |
| 11 | `src/include/bustub_replica/replica_archive_service.h` | 170 | 归档服务：快照+WAL 编排、列举、`FetchSnapshot/FetchWal`、目录命名空间 | `replica_archive_service_test` |
| 12 | `src/bustub_replica/replica_archive_service.cpp` | 313 | `ArchiveSnapshots/ArchiveWal/ArchiveNow/List*/Fetch*`；`snapshots/` 与 `wal/` 两个命名空间 | 16 例 |
| 13 | `test/replica/object_store_test.cpp` | 871 | 26 例：URI/key/Put/Get/File 流式/Exists/List/Delete/not-found/越界/符号链接/校验和/超大/unsupported/S3 占位 | CI 50 target |
| 14 | `test/replica/snapshot_archiver_test.cpp` | 529 | 6 例：两代往返、幂等修复、not-found、篡改拒绝、prefix 隔离、unsupported 分类 | CI 50 target |
| 15 | `test/replica/wal_archive_test.cpp` | 753 | 19 例：磁盘常量/SHA-256/真实段/校验矩阵/manifest/Copy-Fetch 往返 | CI 50 target |
| 16 | `test/replica/replica_archive_service_test.cpp` | 645 | 16 例：配置语义/前缀/未配置失败/快照+WAL 归档幂等/List/Fetch 恢复 | CI 50 target |
| 17 | `scripts/linux/verify_phase6.sh` | 368 | P6 静态门禁（文件/disk 25/61 API/S3 契约/CI 接线）+ 4 新测试 + PITR e2e | CI `p6 static gate` |

> 另有文档 3 个：`docs/整合/26_Phase6现状盘点.md`、`27_Phase6_S6_S3可选适配.md`（本报告新增 28）。
> 计划中的 `snapshot_backend.{h,cpp}`、`local_snapshot_backend.*`、`object_store_snapshot_backend.*`、
> `pitr_planner.*`、`tools/bustub-pitr/**`、`scripts/linux/verify_pitr.sh`、`scripts/phase6/verify_phase6.py`
> **均未交付**（见 §1.5）。

### 1.2 修改文件（21 个；行数为 Phase 5 → Phase 6）

| 类别 | 文件 | 行数 | 说明 |
|---|---|---|---|
| 配置 | `src/include/replication/config.h` / `config.cpp` | 93 → **106** / 197 → **199** | 追加 `archive_prefix`（27 → 28 字段）；`object_store_uri` 注释改为 Phase 6 语义；新 key 解析 |
| 配置 | `src/include/replication/startup.h` / `startup.cpp` | 55 → **56** / 288 → **306** | `ValidateConfig`：URI 格式校验（无 IO/网络）、prefix 校验、无 URI 时 prefix warning |
| Builder | `src/include/bustub_replica/replica_builder.h` / `.cpp` | 158 → **174** / 468 → **541** | 追加 `kObjectStore`（+1 枚举）；`BuildArchiveComponents`（两条装配路径共用）；所有权移交 App |
| App | `src/include/bustub_replica/replica_app.h` / `.cpp` | 327 → **363** / 423 → **439** | 追加 `owned_object_store_` / `archive_service_`（声明顺序 = 析构契约）、`HasArchives()`、`Archives()`、`ArchiveNow()` |
| CLI | `tools/bustub-replica/options.h` / `.cpp` | 83 → **85** / 245 → **253** | `--object-store-uri` / `--archive-prefix` 解析 + `MakeReplicaConfig` 赋值 + usage 2 行 |
| 工具 | `tools/replicationd/replicationd.cpp` | ~552 → **557** | 2 个 flag + 校验 + "不运行归档服务"显式 warning |
| 构建 | `src/replication/CMakeLists.txt` / `src/bustub_replica/CMakeLists.txt` | 1457 B / 308 B | +7 / +1 个源文件；`option(BUSTUB_ENABLE_S3 ... OFF)`；根/`test`/`tools` CMake **不动** |
| 测试（既有扩写） | `test/recovery/startup_test.cpp` / `test/replica/replica_config_test.cpp` / `test/replica/replica_builder_test.cpp` | 11 / 18 / 17 → **20 例** | 新增 URI/prefix 校验语义；Builder 新增 3 例（unsupported URI、file:// 建归档、无 URI 不建） |
| 脚本 | `scripts/linux/ci.sh` | 212 → **239** | `TARGETS` 46 → **50**；新增 `p6 static gate`（quick/full 都跑）与 `p6 pitr e2e` 阶段 |
| 脚本 | `scripts/linux/pitr_restore.sh` / `pitr_truncate_wal.py` / `pitr_test.py` | 48 → **217** / 91 → **527** / 新增 **1114** | P0/P1 修复；`pitr_test.py` 15 例真实格式 e2e |

### 1.3 不改变项（P6-U1–U10 复核）

| 项 | 结果 |
|---|---|
| disk 25 文件（WAL/SnapshotStore/SnapshotFile/HardState/SqlCommand/SQP5） | **25/25 逐 sha256 不变**（`verify_phase6.sh` C1 PASS） |
| `ReplicaServer` 61 兼容 API / 65 公有声明 | **65 via 65 逐字相同**（A2/A3 PASS；基线 `artifacts/ci/t16_s6/public_api_61.txt`） |
| wire（`kMagic` / 39 编解码 / 协议版本） | `tcp_transport.*` / `raft_messages.h` / `client_messages.h` **零改动**（不在修改清单内） |
| `tools/bustub-replica/main.cpp` | **76 行不变**（0 行改动） |
| 根 `CMakeLists.txt` / `test/CMakeLists.txt` / `tools/CMakeLists.txt` | **不改**（mtime 仍为 Phase 4/5 时点；测试 target 由 `GLOB_RECURSE` + reconfigure 发现） |
| Phase 5 `ReplicaBuilder` 公有方法 / one-shot / B0–B10 顺序 | 不变（仅追加可选装配分支 + 1 个枚举值；`replica_builder_test` 20 例回归） |
| `replicationd` 生命周期 / 既有行为 | 不变（只多 2 个配置项 + warning） |
| Phase 5 证据 | `artifacts/ci/p5_*` 只读保留，未重写 |

### 1.4 分层与所有权（旁路归档）

```text
数据面（零改动）：
  ReplicaServer（61 API）→ SnapshotService/SnapshotStore（snap-<i>/） +
  WalLog（wal-<start>.log + CURRENT，TruncateBefore 复制到 archive_dir）

归档面（Phase 6 新增，只读旁路）：
  tools/bustub-replica（--object-store-uri/--archive-prefix）
    └─ ReplicaBuilder::BuildArchiveComponents
         ├─ MakeObjectStore(file:///abs/root) → LocalObjectStore（等待 Builder 移交所有权）
         └─ ReplicaArchiveService（借用 store；读 snapshot_dir / archive_dir）
              ├─ SnapshotArchiver：snapshot_dir/snap-<i>/ ⇄ <prefix>/snapshots/snap-<i>/…
              └─ wal_archive：archive_dir/wal-*.log ⇄ <prefix>/wal/wal-*.log + wal_archive.manifest
    └─ ReplicaApp：owned_object_store_ + archive_service_（App 拥有 store；service 先于 store 析构）
         └─ ArchiveNow()：显式触发一轮（快照 + WAL；幂等）；无后台线程

恢复面：
  PITR 本地：scripts/linux/pitr_restore.sh + pitr_truncate_wal.py（快照 snap-<N>/ + WAL 截断 + hard_state）
  对象存储 → 本地：C++ ReplicaArchiveService::FetchSnapshot/FetchWal（API + 测试；无 CLI）
```

依赖方向不变：`bustub_replica → replication`；`replication` 不反向 include `bustub_replica`（`check_layers.sh` PASS）。

### 1.5 计划 vs 实际（偏差登记，必须与能力边界一起读）

| # | doc25 计划 | 实际交付 | 判定 |
|---|---|---|---|
| 1 | `SnapshotBackend` Port + `LocalSnapshotBackend` + `ObjectStoreSnapshotBackend` | 未实现；`SnapshotArchiver` 直接只读 `SnapshotStore` 目录，`ReplicaArchiveService` 编排 | **未交付（以更小切口替代）** |
| 2 | `SnapshotArchiver` 后台线程 + interval/退避/journal/Stats | 同步无状态服务；无线程/interval/统计；显式 `ArchiveNow()` | **形态变更** |
| 3 | `bustub-pitr` C++ 工具（list/upload/restore）+ `pitr_planner` | 未交付；PITR 用 Python 工具链（修复原脚本 + 15 例 e2e） | **未交付（工具链替代）** |
| 4 | `--target-time` 段边界恢复 + `PITR_TIMELINE` | 未交付；只支持 `--target-index` | **未交付** |
| 5 | 配置 27 → 31 字段（+4） | 27 → **28**（仅 +`archive_prefix`） | **部分交付** |
| 6 | 归档指标 +5（`/metrics` 60 → 65） | 未新增；仍 60 名 | **未交付** |
| 7 | `ci.sh TARGETS` 46 → 52；新测试 6 个 | 46 → **50**；新测试 **4 个**（67 例） | **部分交付** |
| 8 | `tools/CMakeLists.txt` +`bustub-pitr`；`main.cpp` 不动 | 两者均未动（无新工具） | 一致（无工具） |
| 9 | `scripts/phase6/verify_phase6.py` 静态门禁 | 改为 `scripts/linux/verify_phase6.sh`（bash + 内嵌 python 校验 invariants） | **形态变更** |
| 10 | `artifacts/ci/p6_s0_baseline/`、`artifacts/rollback/p6_sN_*/` 证据 | 未落地；证据以 `artifacts/ci/p6_s7/` + `%TEMP%` 快照为准 | **未交付（诚实登记）** |
| 11 | `replicationd` 迁移到 Builder（Phase 6 项） | 未迁移；只加配置解析 + warning | **未交付（仍为后续项）** |

> 偏差的根因：Phase 6 以"**零改动数据面 + 旁路归档**"为硬约束（disk 25 / 61 API 冻结），
> 且本仓库没有 S3 SDK/凭据、没有后台线程的运维需求；实际按"最小可验证切口"交付，
> 把 Port/线程/时间线/指标等留给后续阶段。**计划中未交付项不得按"已实现"表述。**

---

## 2. S1–S7 执行明细

> 实际执行按任务卡并行推进（文件时间线 08:56–10:25），非严格串行；S7 只跑验证 + 文档。
> 各步均有独立可构建/可测试边界；最终由 S7 全量 CI + 静态门禁统一复验。

| 步 | 目标 | 结果 | 关键数字 / 文件 |
|---|---|---|---|
| S1 | `ObjectStore` Port + `LocalObjectStore` | **完成**（08:56–09:02） | 2 头 2 源 = 172/519 + 95/839 行；`object_store_test` 26 例 |
| S2 | `SnapshotArchiver` | **完成**（10:02–10:10） | 223/1147 行；6 例；布局 + `ARCHIVE_META` 提交标记 |
| S3 | WAL 归档 `wal_archive` | **完成**（10:01–10:02） | 181/1167 行；19 例；`WLS1` 严格校验 + manifest + CopyTo/FetchFrom |
| S4 | PITR P0/P1 修复 | **完成**（09:48–09:53） | 脚本 217/527/1114 行；`pitr_test.py` 15 用例；P0-1/2/3 + P1-1/3 |
| S5 | 配置 + Builder/App 接入 | **完成**（10:01–10:15） | 28 字段；`kObjectStore`；`ArchiveNow()`；`replica_archive_service_test` 16 例 + builder +3 |
| S6 | S3 可选占位 + 门禁/CI 接线 | **完成**（10:22–10:25） | `BUSTUB_ENABLE_S3=OFF` 默认；`verify_phase6.sh` 368 行；CI +2 阶段 |
| S7 | 全量验证 + 文档回填 | **完成**（10:33–11:19） | 50 target / 353 用例；CI 16 阶段（首轮 15/16 + 1 例并发 flake，清洁轮 16/16）；coverage / Windows / e2e 见 §10 |

---

## 3. `ObjectStore` Port 与 `LocalObjectStore`（S1）

### 3.1 Port 契约

| 项 | 内容 |
|---|---|
| 方法 | `Put` / `PutFile` / `Get` / `GetFile` / `Exists` / `List` / `Delete` + `Kind()` / `Uri()` |
| 返回 | 一律 `bool + std::string *error`，**不抛异常**；`error` 可为 `nullptr` |
| 错误四分类（稳定前缀） | `not found: ` / `unsupported: ` / `io error: ` / `checksum mismatch: `，`ClassifyObjectStoreError` 可判定 |
| not-found | `Get/GetFile` 的 not-found 可与真错误区分（`IsObjectNotFound`）；`Delete` 不存在 = 成功、`Exists` 用 bool 表示"调用成功"+出参存在性 |
| 幂等 | 同 key `Put` 全量覆盖（最后成功写赢）；`PutFile` 重传安全；`Delete` 幂等 |
| 原子发布 | 成功后对象完整；失败不留下半个可见对象、不破坏旧对象 |
| 线程模型 | 同一实例可并发调用；Port 不管理线程、不缓存、不重试 |

### 3.2 URI / key 规则（纯函数，无 IO）

- 支持 `file:///abs/root`（POSIX 三斜杠）、`file:///C:/dir`（Windows 盘符形式，任何平台可解析）、
  裸绝对目录（`/abs/dir`、`C:/abs/dir`）、`s3://bucket/prefix`（语法可解析，本 build 由工厂显式 unsupported）。
- 拒绝：空串、相对路径、`file://relative`、`file:/abs`、`..` 段、重复 `//`、query/fragment、反斜杠、
  未知 scheme、控制字符。
- 对象 key：可打印 ASCII、`/` 分隔、无首尾 `/`、无 `.`/`..` 段、单段 ≤255 B、总长 ≤1024 B、
  拒绝 `\ <>:"|?*` 与 Windows 设备名、禁止内部目录 `.bustub-object-store`。

### 3.3 `LocalObjectStore` 落盘语义

- 布局 `<root>/<key>`；临时发布区 `<root>/.bustub-object-store/tmp/<pid>-<seq>.tmp`（同文件系统 → rename 原子）。
- 写：写满 + `fflush` + `fsync` → 建父目录 → `rename`（Windows `MoveFileExW(REPLACE_EXISTING|WRITE_THROUGH)`，
  失败重试 3×10ms）→ `fsync` 父目录；失败只清 tmp。
- 安全：父目录 `weakly_canonical` 必须仍在 canonical root 内；路径任一级是符号链接直接拒绝。
- `PutFile/GetFile`：1 MiB 块流式 + size/CRC32 回填与校验；`Get` 整对象上限 256 MiB（防 OOM）；
  `List` 只返回 regular file（符号链接跳过）、key 升序、过滤内部临时目录。
- 测试覆盖：路径穿越/符号链接逃逸/失败保留旧对象/校验和不一致/超大对象/not-found 可区分/Windows 盘符 URI。

---

## 4. `SnapshotArchiver`（S2）

- **远端布局**：`<prefix>/snapshots/snap-<index>/{MANIFEST,state.bin,ARCHIVE_META}`（三个对象齐全才算完整归档）。
- **上传顺序**：`state.bin` → `MANIFEST` → `ARCHIVE_META`（提交标记）；半途失败只留下不完整归档，
  `ListArchived` 忽略、`Fetch/Verify` 报错，**不会假装成功**。
- **`ARCHIVE_META`**：`version/index/term/bytes/state_crc/created_at`（`key=value`，一代一份，提交标记 + 可携带校验元数据）。
- **幂等与修复**：重复归档先回读校验（`verify_remote` 默认 true），一致才跳过；不一致重传修复；
  `verify_remote=false` 时只按 `ARCHIVE_META` + 对象存在性判断。
- **API**：`ArchiveGeneration(index)` / `ListArchived()` / `FetchGeneration(index, dest_dir)`（物化为
  `snap-<i>/` 布局，可直接被 `SnapshotStore` 打开）/ `Verify(index)` / `VerifyAll()`；`key_prefix` 非法路径段直接拒绝。
- **边界**：借用 `ObjectStore`（可为 nullptr → io error，不 crash）；无状态、不加锁、可并发调用；
  **只读本地快照代、只写对象存储**，不改 `SnapshotStore`。
- 测试 6 例：两代往返、幂等修复、not-found、篡改拒绝、prefix 隔离/路径穿越、unsupported 分类。

---

## 5. WAL 归档 `wal_archive`（S3）

- **定位**：只读"已封存"WAL 段（`WalLog::TruncateBefore` 复制到 `archive_dir` 的 `wal-*.log`），
  **不改 `WalLog`、不改盘上格式**。
- **严格校验**（归档段必须完整，不做崩溃恢复式截尾修补）：
  - 段头 20 B：`WLS1`(4) / version(1) / reserved(3) / start_index(4) / base_term(4) / header CRC32(4)；
  - 记录 24 B 头 `WALR` + payload + CRC32；段内边界/空段/半截段全部拒绝；
  - 段与段 index 连续（下一段 start = 上一段 last + 1）；文件名数字与段头 `start_index` 一致；
  - manifest 与磁盘内容逐字段比对（段名/index 范围/记录数/字节数/CRC32/SHA-256），不一致 = 过期/篡改。
- **manifest**（`wal_archive.manifest`，原子写：tmp → fsync → rename → fsync 父目录）：
  `format/first_index/last_index/total_bytes/segment=` 行（含 `file/start/last/records/bytes/crc32/sha256`）。
- **API**：`ListSegments` / `Verify` / `ParseManifest` / `ScanRecords(min,max)`（闭区间，要求归档连续覆盖）/
  `CopyTo(archive_dir, store, prefix)`（严格校验 → 写本地 manifest → 逐段上传 → **manifest 最后写**）/
  `FetchFrom(store, prefix, local_dir)`（先读远端 manifest → 逐段 GetFile → 核对 size/CRC32/SHA-256 → 复核连续性；
  目标目录必须不存在或为空）。
- **P1 加固**：`WalLog::ScanDirectory` 只校验 magic/version、不校验段头 CRC（Phase 5 已知点）；
  Phase 6 **不改 `wal_log.cpp`**，由 `wal_archive` 读取器补齐段头 CRC + 记录 CRC（冻结清单内文件零改动）。
- 测试 19 例：磁盘常量/SHA-256 已知向量/真实 `WalLog` 段交叉解析/manifest/校验矩阵/Copy-Fetch 往返/篡改拒绝。

---

## 6. PITR（S4；Python 工具链 + P0 修复）

### 6.1 形态与文件

| 文件 | 行数 | 职责 |
|---|---|---|
| `scripts/linux/pitr_restore.sh` | 217 | 选 `index ≤ target` 的最大快照代 → 调截断器 → 按 `snap-<N>/` 原布局复制快照 → 生成 `PITR_INFO`/`PITR_WAL_META` |
| `scripts/linux/pitr_truncate_wal.py` | 527 | 校验快照 MANIFEST/`state_crc` + WAL 段头/记录 CRC/连续性，只保留 `(snapshot, target]` 记录并重写合法段 + `CURRENT`，生成 `hard_state` |
| `scripts/linux/pitr_test.py` | 1114 | 本地 PITR e2e **15 用例**（真实 `WLS1` 段 + `snap-<N>` 归档 + 恢复节点 query） |
| `scripts/linux/verify_phase6.sh` | 368 | 动态验收含 PITR e2e（CI `p6 pitr e2e` 阶段复用 `pitr_test.py`） |

> **口径修正**：计划中的 `tools/bustub-pitr` C++ 工具、`pitr_planner`、`--target-time`/`PITR_TIMELINE`
> **均未交付**；PITR 只支持 `--target-index`，且 `pitr_restore.sh` **只读本地目录归档**（对象存储归档需先用
> C++ `ReplicaArchiveService::FetchSnapshot/FetchWal` 物化到本地，无 CLI 封装）。此点必须写进对外口径。

### 6.2 P0 修复（Phase 6 前后对照）

| 编号 | 修复前（doc26 §4.6 实测） | 修复后（Phase 6） | 验证 |
|---|---|---|---|
| P0-1 | `pitr_truncate_wal.py:44` 段头 magic 校验成 `b"WALR"`，真实段头是 `WLS1` → 真实归档第一个段即失败 | `SEG_MAGIC = b"WLS1"`（`0x31534C57`），并校验段头 CRC（`Crc32(前16B)`） | `pitr_test.py` `test_bad_segment_magic_rejected` / `test_bad_segment_header_crc_rejected`；BEFORE-1 复现"bad segment magic" vs AFTER-1 恢复成功 |
| P0-2 | `pitr_restore.sh:39` 把快照**摊平**复制到 `$OUT/snap/`，`SnapshotStore` 只认 `snap-<N>/` → 启动报 "snapshot is older than the compacted wal" | 保持 `$OUT/snap/snap-<N>/{MANIFEST,state.bin}` 原布局并断言；`CURRENT.base_index == snapshot_index` 自检 | BEFORE-2 `replicationd` exit=1（snapshot=0）；AFTER-1 布局 `snap-12/` + 恢复节点启动 PASS |
| P0-3 | 不恢复 `hard_state`：恢复节点 `term=0` 而快照 `last_term=3` → term 回退风险 | 生成 20 B `HST1`：`term = max(快照 last_term, WAL max term)`、`voted_for=-1`；`PITR_INFO` 记录 `hard_state_term` | `test_hard_state_prevents_term_rollback`；AFTER 恢复节点启动 `log=13 term=3`，选举 `term=4` 不回退 |

### 6.3 P1 修复与仍开放项

| 编号 | 状态 | 说明 |
|---|---|---|
| P1-1（精确 target） | **已修** | 截断后断言 `last_index == target`（`PITR_WAL_META.last_wal_index`）；归档提前结束 → exit 7；不再静默少恢复 |
| P1-2（target == snapshot 合法） | **未采用**（有意） | 仍要求 `target > snapshot_index`（exit 4），`test_target_equal_snapshot_rejected` 锁定；纯快照恢复留给后续 |
| P1-3（CRC/连续性） | **已修** | 段头 CRC、记录 CRC、段连续性、半截段全部校验；坏归档 exit 6 |
| P1-4（生产归档链/retention） | **部分** | C++ 侧已有归档/Fetch 能力，但无自动归档/保留策略；PITR 仍依赖已有本地归档目录 |
| P1-5（失败清理输出目录） | **部分** | 非空输出需 `--force`；本次新建输出目录失败时整目录清理；预存目录只清本次已知产物 |
| P2-1/2/3/4 | **已修/部分** | target 正整数校验；`PITR_INFO` 含 `state_machine/format/term`；只复制 `(snapshot, target]`；单节点归档假设仍在 |

### 6.4 退出码契约（`pitr_restore.sh` / `pitr_truncate_wal.py`）

| 码 | 含义 |
|---|---|
| 0 | 成功（快照 + 截断 WAL + `hard_state` + `PITR_INFO` 全部产出） |
| 2 | 参数/用法/输出目录非空且未 `--force` |
| 3 | 快照归档缺失或 MANIFEST/`state_crc` 非法 |
| 4 | `target ≤ 所选快照 index`（必须严格晚于快照 base） |
| 5 | WAL 缺段/不连续 |
| 6 | WAL 段头/记录 CRC 或格式损坏 |
| 7 | WAL 归档在 target 之前结束（`last_index != target`） |

### 6.5 `pitr_test.py` 15 个 e2e 用例（真实格式）

`test_basic_pitr_and_runtime`（恢复节点启动后 `log==target`、`term>=快照 term`、按 key 校验精确状态）、
`test_target_equal_snapshot_rejected`、`test_target_before_only_snapshot_rejected`、
`test_bad_record_crc_rejected`、`test_bad_segment_header_crc_rejected`、`test_bad_segment_magic_rejected`、
`test_snapshot_crc_corrupt_rejected`、`test_older_snapshot_selected_and_replayed`、`test_missing_segment_gap_rejected`、
`test_archive_ends_before_target_rejected`、`test_hard_state_prevents_term_rollback`、
`test_post_gc_archive_starting_after_snapshot`、`test_multi_segment_restore`、
`test_truncation_drops_records_beyond_target`、`test_output_dir_policy`。

> 数据来源：默认用仓库内真实产物 `artifacts/backup-verify`（3 节点在线备份生成的 `snap-12` + `wal-*.log`），
> 缺失时自动启动 3 节点 `replicationd` 生成夹具；因此"真实 `WalLog` 写出的 `WLS1` 段"被直接交叉验证。

---

## 7. 配置 / `ReplicaBuilder` / `ReplicaApp` 接入（S5）

### 7.1 配置（27 → 28 字段）

| 字段 | 变化 | 语义 |
|---|---|---|
| `object_store_uri` | 语义激活（字段本身 Phase 5 已存在） | 空 = 关闭归档；非空必须可解析（`file:///abs/root` 本 build 支持；`s3://bucket/prefix` 语法合法但工厂 unsupported）；**只校验格式，不探测目录/不做网络 IO** |
| `archive_prefix` | **新增（第 28 字段）** | 远端命名空间前缀；空 = URI 根；须通过 `ValidateObjectKey`（无首尾 `/`、无 `..`/反斜杠/控制字符）；`object_store_uri` 为空时被忽略并给 **warning** |
| 其余 26 字段 | 不变 | 顺序/默认值/解析语义逐字保留（只追加原则） |

- `--check-config`：合法 `file://` → 无 error；非法 URI → error（exit 2）；`s3://` 语法合法（error 推迟到
  Builder `kObjectStore`，fail-fast 不静默）；`archive_prefix` 无 URI → warning。
- CLI：`bustub-replica --object-store-uri/--archive-prefix`（帮助文本 + `MakeReplicaConfig` 赋值）；
  `replicationd --object-store-uri/--archive-prefix`（只解析/校验，**不运行归档服务**，显式 warning）。
- 凭据：本 build 无真实远端实现，**不涉及凭据**；S3 真实实现要求凭据只从环境变量读取（本仓不实现）。

### 7.2 `ReplicaBuilder`

- 追加 **1 个**失败分类 `ReplicaBuildFailure::kObjectStore`（枚举尾部追加，旧值不变）。
- `BuildArchiveComponents(config, &object_store, &archive_service, error)`：两条装配路径（显式依赖注入 /
  `WithOwnedRuntime`）**共用**；`object_store_uri` 为空 = Phase 5 行为（不创建任何对象存储对象）；
  非空时 `MakeObjectStore` 失败 → `kObjectStore`（URI 非法 / s3 unsupported）；`ReplicaArchiveService` 构造异常也归 `kObjectStore`。
- 所有权：`ObjectStore` 由 Builder 创建并移交 App；`ReplicaArchiveService` 只借用（裸指针）。
- 本地目录只以字符串记入 `ReplicaArchiveOptions`（`snapshot_dir` / `archive_dir` / `archive_prefix` / `verify_remote`），
  不持有 `SnapshotStore`/`WalLog` 指针（旁路只读，不与数据面共享对象）。

### 7.3 `ReplicaApp`

- 新增成员（声明顺序 = 析构契约）：`owned_object_store_` → `archive_service_`（service 先于 store 析构）→ `server_`。
- 新增 API：`HasArchives()`、`Archives()`（只读视图）、`ArchiveNow(error)`（显式一轮归档；未配置 = false + error）。
- **无后台线程、无 interval、无自动触发**：`ArchiveNow()` 只做本地目录只读扫描 + 对象存储 I/O，
  不改 Raft 状态、不改 `SnapshotStore`/`WalLog`；任一步失败返回 false（前面的代可能已上传，重试幂等）。

### 7.4 接入未闭环项（重要）

1. **没有触发点**：`bustub-replica` 没有 `--archive-now`/定时归档 flag，`main.cpp` 也不调用 `ArchiveNow()`；
   当前只有嵌入式调用方（测试）能触发。`replicationd` 明确 warning "不运行归档服务"。
2. **没有指标**：`/metrics` 仍只有 Phase 5 的 60 个名称；无上传/失败/延迟/落后量。
3. **没有 retention/GC 前钩子**：快照默认只保留 2 代，历史代在 GC 时直接删除；归档是否赶在 GC 前完成不可控。
4. **对象存储→PITR 无 CLI**：`FetchSnapshot/FetchWal` 只有 C++ API 与单测覆盖。

---

## 8. S3 可选适配（S6；仅占位）

| 编译开关 | `MakeObjectStore("s3://...")` | `MakeS3ObjectStore("s3://...")` | 网络 I/O |
|---|---|---|---|
| `BUSTUB_ENABLE_S3=0`（默认） | `nullptr` + `unsupported: ...`（不变） | `nullptr` + `unsupported: ... BUSTUB_ENABLE_S3=0 ... external AWS SDK` | 无 |
| `BUSTUB_ENABLE_S3=1` | 同上（不变） | 返回 `S3PlaceholderObjectStore`（`Kind()=="s3-placeholder"`），**所有 I/O `unsupported:` 失败** | 无 |
| `MakeS3ObjectStore("file:///...")` | — | `nullptr` + `unsupported: not an s3 object store URI` | 无 |

- 静态门禁 `verify_phase6.sh` S4a–S4h 锁定：默认 OFF、明确 unsupported 文案、无 AWS/curl/openssl SDK 依赖。
- `object_store_test` 新增 2 例：`OptionalS3AdapterIsExplicitlyUnsupportedOrPlaceholder`（两种构建都成立）、
  `OptionalS3AdapterRejectsNonS3Uris`。
- **真实 S3 Adapter 还需要**：外部 AWS SDK（或 SigV4+libcurl）、凭据链、分页 List、Multipart、重试/超时、
  错误分类对齐、独立 `s3_object_store_test`（需凭据）——均**不在本仓库交付范围**。
- **禁止声称**："支持 S3/OSS"、"云端对象存储可用"、"`BUSTUB_ENABLE_S3=1` 即启用"。

---

## 9. 测试与门禁

### 9.1 CI target 与用例

| 项 | Phase 5 | Phase 6 | 变化 |
|---|---|---|---|
| `ci.sh TARGETS` | 46 | **50** | +4（object_store / snapshot_archiver / wal_archive / replica_archive_service） |
| 复制层测试文件 | 46 | **50** | `test/replica` 18 + `test/recovery` 32 |
| Linux 每构建用例 | 283 | **353** | +70（新 4 target 67 + builder +3） |
| Windows 每构建用例 | 181（39 target） | **318**（50 target） | POSIX-only 用例编译掉/`GTEST_SKIP` |

新 target 用例数：`object_store_test` **26** / `snapshot_archiver_test` **6** / `wal_archive_test` **19** /
`replica_archive_service_test` **16** = **67**；`replica_builder_test` 17 → **20**。

### 9.2 `verify_phase6.sh`（静态门禁 4 组 / 7 条 PASS 断言）

1. **S1 文件存在**：20 个 Phase 6 交付文件（含 `docs/整合/27_Phase6_S6_S3可选适配.md`）。
2. **S2 不变量**：disk 25 文件 25/25 sha256；`ReplicaServer` 65 条公有声明 = `public_api_61.txt` 基线（61 兼容 API）。
3. **S4 S3 契约**：`option(BUSTUB_ENABLE_S3 ... OFF)`、`MakeS3ObjectStore` 明确 unsupported、无 SDK 依赖。
4. **S5 CI 接线**：`TARGETS` 含 4 个新测试 + `verify_phase6.sh` 静态门禁 + `pitr_test.py` e2e。

动态部分：4 个新 target 全绿 + `pitr_test.py` 15/15。`--static-only` 实测 **PASS（4 组 / 7 条断言：S1 / C1 / A2 / A3 / S2 / S4 / S5）**。

### 9.3 CI 阶段

| 模式 | Phase 5 | Phase 6 |
|---|---|---|
| full | 14 阶段 | **16 阶段**（+`p6 static gate`、+`p6 pitr e2e`） |
| quick | 7 阶段 | **9 阶段**（同上，两个 p6 阶段都在 quick 跑） |

> full CI 中 `format check` 因**未安装 clang-format** 跳过（非 Phase 6 引入，登记为环境限制）。

### 9.4 配置测试

`replica_config_test` 18 例 + `startup_test` 11 例：覆盖默认值/解析/别名/未知 key/URI 合法与非法/prefix warning/
s3 语法合法但 Build fail-fast；旧的 27 字段 golden 语义不回退。

---

## 10. S7 全量验证数字

> 证据：`artifacts/ci/p6_s7/`（`SUMMARY.md`、`linux_full_ci.log`、`ci_phases.tsv`、`coverage_summary.txt`、
> `windows_tests/`、`windows_tests_rerun/`、`e2e_process/`、`ops/`、`source_manifest_*.sha256`、`final_check.log`）。
> 机器：Windows 11（MSYS/Git Bash）+ WSL2（Linux），源码树为同一 `/mnt/c` 工作区（双平台源码清单哈希一致）。

### 10.1 Linux/WSL 全量 CI（`artifacts/ci/p6_s7/linux_full_ci.log` + `run1/` + `run2/`）

| 项 | 结果 |
|---|---|
| 第 3 轮（清洁轮）阶段 | **16/16 PASS**（build / unit / layer / docs / format / p6 static / online backup / p6 pitr e2e / stress / p4 / p5 / ASan / TSan / UBSan / Valgrind / coverage） |
| 第 3 轮耗时 | **430 s**（11:05:56–11:13:06，增量复用 build；首轮冷构建 1303 s） |
| 首轮（`run1/`，10:36:05–10:57:48） | **15/16 ok，1303 s**；唯一失败 = unit tests 阶段 `replica_no_setter_after_start_test` watchdog abort（当轮该 target 0 用例；与 Windows 50 target 测试/构建并发争用） |
| Flake 复验 | 首轮 no_setter 隔离 **3/3 PASS**（2 tests，约 0.5 s/次）；第 2 轮 ASan 的 `replication_concurrency_test` 属 1 s 选举窗口时序敏感，隔离 **ASan 5/5 + base 3/3 PASS**；第 3 轮无并发后全绿 → 判为**既有测试时序 flake**，非 Phase 6 回归 |
| 单测 | **50 target / 353 用例，0 失败 0 skip**（清洁轮；首轮 base 实跑 351，另 2 例因 abort 未计入） |
| 四构建执行 | 第 3 轮 base/ASan/TSan/UBSan 各 353 例 = **1412 次用例执行、0 失败** |
| 第 2 轮（`run2/`，10:58:24–11:05:03） | 15/16：ASan 阶段 `replication_concurrency_test` `std::terminate()`（非 ASan 内存错误，疑与上轮残留进程/端口相关）；隔离与第 3 轮后 ASan ok |
| 压测 | `tcp_robustness_test` + `replication_protocol_test` 各 `--gtest_repeat=10 --gtest_shuffle` PASS |
| P6 新测试 ×3 轮 | 4 gtest + `pitr_test.py` = **15 次运行 / 246 用例通过 / 0 失败**（gtest 201 + PITR 45） |
| 分层/文档 | `check_layers.sh` PASS；`lint_docs.py` PASS（**66 个文件**） |
| 运维回归 | `verify_phase6.sh` 全量 **PASS=9 FAIL=0**（7 s，含 `pitr_test.py` 15/15）；`verify_p4.sh` PASS、`verify_p5.sh` PASS（20 s soak）、`verify_backup.sh` PASS |

> **证据口径**：首轮（含 flake）证据完整保留在 `artifacts/ci/p6_s7/run1/`（含 `coverage_*.info`、逐 target 日志）；
> 第 2 轮失败证据保留在 `artifacts/ci/p6_s7/run2/`；第 3 轮（最终）写入 `artifacts/ci/p6_s7/linux_full_ci.log` +
> `wsl_tmp_logs/` + `ci_phases.tsv`。报告以**第 3 轮清洁跑**为准，并保留第 1/2 轮 flake 事实（不隐去）。

### 10.2 sanitizer

| 阶段 | 结果 |
|---|---|
| ASan | **0 error**（`ASAN_OPTIONS=detect_leaks=1`，50 target） |
| TSan | **0 races**（50 target；P6 归档服务为同步实现、无后台线程） |
| UBSan | **0 runtime error**（50 target） |
| Valgrind | **0 error / 无泄漏**（memcheck；`ci.sh` 的代表 target = `replication_protocol_test`） |

### 10.3 覆盖率（`artifacts/ci/p6_s7/coverage_summary.txt`）

| 口径 | Phase 5 | Phase 6 | 变化 |
|---|---|---|---|
| `src/replication` 源文件 | 19 | **24**（+object_store/local_object_store/s3_object_store/snapshot_archiver/wal_archive） | +5 |
| 行覆盖 | 83.7%（4625/5527） | **81.2%（6391/7875）** | **-2.5 pt（未达 83.7% 门槛）** |
| 函数覆盖 | 93.6%（408/436） | **95.0%（531/559）** | +1.4 pt |
| 分支覆盖 | 51.5%（3823/7425） | **46.4%（5618/12096）** | -5.1 pt |

> **判定**：按 doc25 P6-D8 "行覆盖率不低于 Phase 5 的 83.7%" → **未达标**（81.2%，差 2.5 pt）；
> 但相对**既有 79.0% 行门槛**仍为 **PASS**（+2.2 pt），因此结论是"绝对门槛通过、相对 Phase 5 下降"。
> 原因：新增源码约 +2348 行（`local_object_store.cpp` 839、`snapshot_archiver.cpp` 1147、`wal_archive.cpp` 1167 等
> 以错误路径/Windows 分支/防御性检查为主），分子 +1766 行不足以抵消分母扩张。
> 函数覆盖 95.0% 说明"公开函数基本都被触达"，但**行/分支覆盖下降必须登记为缺口**（R-P6-13）。

**新增模块逐文件覆盖**（`coverage_per_file.txt`）：

| 文件 | 行覆盖 | 函数覆盖 | 分支覆盖 |
|---|---|---|---|
| `object_store.cpp` | 90.6%（298） | 100%（28） | 60.6%（485） |
| `local_object_store.cpp` | **68.2%（512）** | 100%（26） | **32.7%（1058）** |
| `snapshot_archiver.cpp` | **70.3%（735）** | 100%（34） | **33.5%（1686）** |
| `wal_archive.cpp` | **76.4%（774）** | 100%（32） | **38.9%（1398）** |
| `s3_object_store.cpp` | 100%（16） | 100%（3） | 63.6%（22） |
| `replica_archive_service.cpp`（`src/bustub_replica`） | 85.9% | 100% | 46.4% |

> 新增模块函数覆盖全 100%，但行/分支覆盖集中在 **`local_object_store` 的 Windows/错误发布路径**、
> **`snapshot_archiver` 的损坏修复路径**、**`wal_archive` 的截断/ manifest 异常路径**——这是后续补测的优先点。
> 另：`src/bustub_replica` 不在 `ci.sh` 默认 extract 范围，本次用 `coverage_full.info` 单独 extract 补充：
> **7 文件 / 行 69.8%（1432/2052）/ 函数 88.1%（133/151）/ 分支 37.7%（1183/3134）**
> （含 `replica_archive_service.cpp`；与 `src/replication` 数字不混算）。

### 10.4 进程级 e2e 与运维

| 项 | 结果 |
|---|---|
| 3 节点 SQL e2e（进程级） | **PASS**（3 节点选主 → CREATE/INSERT → kill follower → 原目录重启 → 自动追平 `last_applied=4 ≥ max_commit=4` → healthz 3/3 200；`E2E_RESULT=PASS`） |
| `verify_p4.sh` / `verify_p5.sh` | **PASS**：`verify_p4`（kill -9 后 474 ms 选主、恢复节点 log=35）；`verify_p5`（20 s soak：219 ACK / 73 轮、min commit=225、RSS 5512 KB / 8 threads）；`verify_backup.sh` PASS（在线快照 index=11 + 恢复闭环）；`verify_pitr(local)` 15/15 PASS |
| Phase 5 门禁（退役） | `scripts/phase5/verify_phase5.py` **静态 34/45**（设计内：Phase 5 冻结基线期待 46 target/旧文件集；失败项 = target 50≠46、P6 新文件/CMake/options/replicationd 变更、K1–K3 基线漂移）；`verify_phase5.sh --no-static` **rc=0 PASS**（动态 3 节点 e2e 全过）；按 doc25 §8.4，Phase 5 门禁**退役为历史证据**，A/B/C 不变量由 `verify_phase6.sh` 继承并通过 |
| PITR e2e | **15/15 PASS**（真实 `WLS1` 段 + `snap-<N>` 归档 + 恢复节点 query） |
| 源码漂移/卫生 | `SOURCE_DRIFT_DURING_S7=NONE`；WSL vs Windows 源码清单 `IDENTICAL`；6 个 build 目录保留（build/build-linux/build-asan/build-tsan/build-ubsan/build-cov）；无残留进程/监听端口/临时夹具 |

---

## 11. Windows（专项）

| 项 | 结果 |
|---|---|
| reconfigure + 重建 | **97/97 步，0 error / 0 warning**，**50/50 个 CI test exe** 产出（构建 72 s） |
| 运行 | **50 target / 318 用例**：**309 passed / 7 skipped / 2 failed** |
| POSIX-only | **7 个 target 整文件/整组编译掉**（`auth/multi_node/crash_matrix/append_batch/prevote/fault_rpc/cluster_faults_test` 在 Windows 为 0 用例；Linux 侧合计 19 例）；另有 **7 例 `GTEST_SKIP`**（fork/kill、raw socket、对称 Raft、POSIX-only HTTP scrape / shutdown 用例、slow-follower 状态查询、Windows 不支持目录符号链接）。Windows 318 个编译用例 vs Linux 353，**35 例 POSIX-only 差异**（`platform_delta_summary.txt`；含 7 个整文件 target + 各文件内 POSIX-only 用例） |
| 失败 1：`snapshot_archiver_test` | `DuplicateArchiveIsIdempotentAndRepairsCorruption` 首次失败（Windows rename 瞬时 `Permission denied`，98 ms）；复跑 2/2 轮 6/6 全绿 → **判为 Windows 文件系统 flake**，非确定性 |
| 失败 2：`replica_sql_e2e_test` | 3 轮中 1 轮绿（18 s）/2 轮红（44.7 s、38.7 s）；**Windows 3 节点 SQL e2e 不稳定**（Phase 5 既有平台敏感项，非 Phase 6 新代码） |
| P6 单测（Windows） | `object_store_test` **25/26 + 1 skip**（不支持的目录符号链接）、`snapshot_archiver_test` **5/6**（首轮 rename flake，复跑 6/6）、`wal_archive_test` **19/19**、`replica_archive_service_test` **16/16** |
| PITR | **不跑**（`pitr_restore.sh`/`pitr_test.py` 是 POSIX/MSYS 工具链；Windows 只跑 4 个新单测） |
| `--help` / CLI | `bustub-replica --help/--version` 可用；`replicationd` 可用 |
| TSan | Windows 无 TSan（环境限制，Phase 5 遗留口径） |

---

## 12. 残余风险与不能声称

### 12.1 残余风险（按严重度）

| 编号 | 级别 | 风险 | 影响 / 缓解 |
|---|---|---|---|
| R-P6-01 | **High** | **归档链未闭环**：无后台线程/定时器、`bustub-replica` 无触发 flag、`replicationd` 不归档 | "自动备份"不能声称；当前只能在嵌入式调用方显式 `ArchiveNow()`；缓解：运维脚本 + 后续 Phase 加触发点 |
| R-P6-02 | **High** | 真实 S3/OSS 不可用（仅占位） | 远端对象存储能力不能声称；`file://` 本地目录可用；缓解：后续引入外部 SDK Adapter |
| R-P6-03 | Medium | PITR 无对象存储 CLI：`FetchSnapshot/FetchWal` 只有 C++ API | "一条命令从对象存储恢复"不成立；需嵌入调用或补工具 |
| R-P6-04 | Medium | PITR 无 `--target-time`（WAL v1 无记录时间戳，disk 冻结） | 只支持精确 `--target-index`；秒级/任意时间点不能声称 |
| R-P6-05 | Medium | Python 截断器与 C++ 落盘格式双实现，存在格式漂移风险 | 15 例 e2e + 磁盘常量/CRC 交叉校验缓解；长期建议收敛到 C++ 实现 |
| R-P6-06 | Medium | 快照本地只保留 2 代、无 GC 前归档钩子、无远端 retention | 归档可能来不及赶在 GC 前完成；旧代会被 `SnapshotStore` 删除 |
| R-P6-07 | Medium | 无对象存储指标（上传/失败/延迟/落后量） | 可观测性缺口；指标注册集与 Phase 5 一致（未新增） |
| R-P6-08 | Medium | `replicationd` 未迁移 Builder、不运行归档服务 | 生产入口（replicationd）无归档；`bustub-replica` 才有配置面 |
| R-P6-09 | Medium | Windows e2e flaky（`replica_sql_e2e_test` 1/3 绿）+ Windows 无 PITR e2e/TSan | 不能声称"全平台全绿/零 flake" |
| R-P6-10 | Low | CI 时长超预算（首轮冷构建 1303 s、清洁轮增量 430 s；Phase 5 已 1025 s，Phase 6 再 +2 阶段） | 开发反馈变慢；quick 模式 9 阶段缓解 |
| R-P6-11 | Low | **无持久回滚快照** `artifacts/rollback/p6_*`；备份只在 `%TEMP%`（非持久） | 回滚证据缺口（§13 登记） |
| R-P6-12 | Low | `format check` 因未安装 clang-format 跳过 | 格式门禁未实际执行（环境限制） |
| R-P6-13 | **Medium** | **行覆盖 81.2% 低于 Phase 5 的 83.7%**（P6-D8 覆盖门禁未达标）；新增代码错误路径/Windows 分支覆盖不足 | 回归风险主要在 `local_object_store`/`snapshot_archiver`/`wal_archive` 的错误分支；后续补定向用例（≥83.7%） |
| R-P6-14 | Low | 首轮 CI 出现 1 例并发争用 flake（`replica_no_setter_after_start_test` watchdog）；第 2 轮 ASan 出现 1 例 `std::terminate` 偶发（`replication_concurrency_test`） | 隔离/第 3 轮均 PASS；建议 CI 串行跑 Linux/Windows 并清理残留进程/端口 |
| R-P6-15 | Low | Phase 5 时点门禁 `scripts/phase5/verify_phase5.py` 在 Phase 6 后 **34/45 FAIL**（按计划退役） | 失败项均为"Phase 5 时点数字/白名单"断言（TARGETS=46 / `replicationd` 未迁移 / 12 新增文件等），不是不变量破坏；A/B/C 不变量由 `verify_phase6.sh` 继承并通过 |

### 12.2 不能声称

1. ❌ "支持 S3/OSS 对象存储" / "云端备份可用" / "`BUSTUB_ENABLE_S3=1` 即启用"。
2. ❌ "自动备份 / 自动归档"：无后台线程/定时器/CLI 触发点。
3. ❌ "生产级备份恢复" / "秒级 RPO / 任意时间点 PITR" / "跨节点一致时间点"。
4. ❌ "一条命令从对象存储 PITR 恢复"：对象存储→本地只有 C++ API，无 CLI。
5. ❌ "Windows 全绿 / 零 flake / 全平台验证通过"：2 例失败 + Windows 无 PITR e2e/TSan。
6. ❌ "Ports & Adapters 全量重构完成"：`SnapshotBackend` Port、`replicationd` 迁移、指标注销句柄等仍未做。
7. ❌ "对象存储指标已覆盖"：未新增指标。
8. ❌ "覆盖率不降 / P6-D8 全过"：行覆盖 81.2% **低于** Phase 5 的 83.7%（函数 95.0% 上升、分支 46.4% 下降）。
9. ❌ "disk/wire 任意细节可改"：disk 25 文件、61 API 仍为冻结基线。

### 12.3 可以声称（有证据）

1. ✅ `ObjectStore` Port + `LocalObjectStore`（`file://`）+ `SnapshotArchiver` + `wal_archive` +
   `ReplicaArchiveService` 落地；快照/WAL 归档上传/列举/下载/校验有 67 例单测覆盖。
2. ✅ PITR 本地精确恢复（`--target-index`）：快照 `snap-<N>/` 布局正确、WAL 精确截断到 target、
   `hard_state` term 不回退；15/15 真实格式 e2e。
3. ✅ 50 target / 353 用例 Linux 全绿；CI 16 阶段 PASS；sanitizer 0；覆盖率见 §10.3。
4. ✅ 61 API / disk 25 文件 / `main.cpp` / 根与 test/tools CMake 不变。
5. ✅ S3 边界诚实：默认 OFF、ON 仅占位、无 SDK、无网络。

---

## 13. 回滚点

> 仓库无 git；Phase 6 **未落地**计划中的 `artifacts/rollback/p6_sN_*` 持久快照（R-P6-11），
> 以下为实际可用回滚点与逻辑回退顺序。

| 回滚点 | 位置 | 内容 | 恢复方式 |
|---|---|---|---|
| **pre-S7 树（代码回滚点）** | 当前工作树 | S7 只跑验证 + 改文档；`source_manifest_wsl/windows/final` 一致 | 无需改动源码 |
| pre-S6 快照 | `%TEMP%\p6_s6_backup\`（33 文件 + `MANIFEST.sha256`） | 全部 Phase 6 修改文件 + 新文件在 S6 前的内容 | `sha256sum -c MANIFEST.sha256` 校验后覆盖；删 S6 新增文件；reconfigure + `ci.sh --quick` |
| PITR 脚本 before | `%TEMP%\p6_s4_backup\`（`pitr_restore.sh`、`pitr_truncate_wal.py`） | P0 修复前原文 | 覆盖 2 文件（**回退后 PITR 不可用**，仅供差分/复现） |
| P0 before/after 探针 | `%TEMP%\p6_s4_work\`（`evidence/`、`before/`） | 修复前失败复现与修复后成功样例 | 只读证据，不用于回滚 |

**逻辑回退顺序（每块独立可构建）**：

1. **PITR/门禁块**：覆盖 `scripts/linux/pitr_*.{sh,py}` 原文 + `ci.sh`（去 `p6 static gate`/`p6 pitr e2e`）+
   删 `scripts/linux/verify_phase6.sh`。→ 回 Phase 5 的 14 阶段 / 46 target。
2. **接入块**：回退 `config.h/cpp`、`startup.h/cpp`、`options.h/cpp`、`replicationd.cpp`、`replica_builder.*`、
   `replica_app.*`、2 个 CMake；删 `replica_archive_service.*`。→ 配置回 27 字段，`object_store_uri` 回"非空即 error"。
3. **归档模块块**：删 `object_store.*`、`local_object_store.*`、`snapshot_archiver.*`、`wal_archive.*`、
   `s3_object_store.*` 及 CMake 行、4 个新测试、`ci.sh` 的 4 个 target。→ 回 Phase 5 的 46 target。
4. **测试扩写**：`startup_test` / `replica_config_test` / `replica_builder_test` 覆盖回 Phase 5 版本。

> 每次回退后必须：① `cmake -S . -B <build>` reconfigure（test `GLOB_RECURSE` 必须重配）；
> ② `bash scripts/linux/ci.sh --quick`；③ 若回退 PITR，确认 `pitr_test.py` 不再被 CI 引用。

---

## 14. 证据索引

| 路径 | 内容 |
|---|---|
| `artifacts/ci/p6_s7/SUMMARY.md` | S7 总账（本报告 §10/§11 的原始出处） |
| `artifacts/ci/p6_s7/linux_full_ci.log` / `ci_phases.tsv` | Linux 16 阶段结果与耗时 |
| `artifacts/ci/p6_s7/base_counts_linux.tsv` / `*_per_target.tsv` | 50 target 逐项用例计数 |
| `artifacts/ci/p6_s7/coverage_summary.txt` / `coverage_replication.info` | `src/replication` 覆盖率 |
| `artifacts/ci/p6_s7/windows_tests/`（`summary.tsv`/`*.log`/`*.xml`/`skips_detail.txt`） | Windows 50 target 逐项结果、跳过与失败明细 |
| `artifacts/ci/p6_s7/windows_tests_rerun/` | 2 个失败 target 的 2 轮复跑分类 |
| `artifacts/ci/p6_s7/{30_tests3x.sh,40_e2e_process.sh,41_ops.sh,60_summarize_ci.sh,61_platform_delta.sh,70_final_check.sh}` | S7 验证脚本（可复跑） |
| `artifacts/ci/p6_s7/{run1/,run2/,isolated_rerun/}` | 前两轮 flake 原始证据 + 隔离复跑（no_setter ×3、replication_concurrency ASan ×5/base ×3） |
| `artifacts/ci/p6_s7/source_manifest_{wsl,windows,final}.sha256` | 双平台源码一致性 / 无漂移证明 |
| `artifacts/ci/p6_s7/final_check.log` | build 目录保留、无残留进程/端口 |
| `%TEMP%\p6_s4_work\evidence\` | PITR before（magic/摊平/无 hard_state/静默少恢复/坏 CRC）与 after 探针 |
| `%TEMP%\p6_s6_backup\` | pre-S6 33 文件快照 + `MANIFEST.sha256`（回滚点） |
| `artifacts/ci/p5_s1_baseline/disk_format.sha256` | disk 25 冻结基线（P6 门禁 C1） |
| `artifacts/ci/t16_s6/public_api_61.txt` | 61 API 冻结基线（P6 门禁 A2/A3） |

---

## 15. 复现命令（最短路径）

```bash
# 1) 静态门禁（~10 s；Windows/Linux 均可，只读）
bash scripts/linux/verify_phase6.sh --static-only

# 2) 4 个新单测（Linux/WSL）
cmake --build build-linux -j"$(nproc)" --target object_store_test snapshot_archiver_test \
  wal_archive_test replica_archive_service_test
for t in object_store_test snapshot_archiver_test wal_archive_test replica_archive_service_test; do
  ./build-linux/test/"$t" --gtest_brief=1 || exit 1
done

# 3) PITR 本地 e2e（15 用例；需要 build-linux/bin/{replicationd,raftctl}）
python3 scripts/linux/pitr_test.py --build-dir build-linux

# 4) 动态 P6 验收（静态 + 4 单测 + PITR e2e）
BUILD_DIR=build-linux bash scripts/linux/verify_phase6.sh

# 5) 全量 CI（16 阶段 / 50 target；Linux/WSL）
bash scripts/linux/ci.sh

# 6) 文档检查
python3 scripts/lint_docs.py

# 7) Windows 重建（Git Bash；PATH 需含 VS 自带 Ninja）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build -j
./build/test/object_store_test.exe --gtest_brief=1
```

---

## 16. 文档回填清单（本次 docs-only 任务）

| 文档 | 回填内容 |
|---|---|
| `docs/整合/28_Phase6完成报告.md` | 本文件（新增，Phase 6 最终口径） |
| `docs/整合/00_总纲.md` | §1 目录表补 25–28；§3 能力边界与数字更新为 **50 target / 353 用例 / 16 阶段**；对象存储/PITR/S3 口径 |
| `docs/整合/11_Phase1-6检查与剩余问题.md` | 头部状态 + §0 状态表 Phase 6 → ✅；§6 改为完成态；§7.2/§7.3 缺口更新；§8 数字回填；§9/§10 下一步与诚实边界 |
| `docs/整合/25_Phase6实施计划.md` | `§0.0 Phase 6 最终状态回填`（计划 vs 实际、PITR/S3 修正、数字）；§12 回滚/回填清单更新；计划正文保留写作时点快照 |
| `docs/整合/26_Phase6现状盘点.md` | `§0.0 Phase 6 最终状态回填`（盘点结论如何被采用/修正）；§4.6 缺陷最终修复状态；§4.7/§6.5/§8.5 完成态 |
| `docs/整合/27_Phase6_S6_S3可选适配.md` | §0 与 §5 更新为**验收结论（PASS，占位口径）** + 最终验证证据 |
