# 25 Phase 6 实施计划（ObjectStore Port / LocalObjectStore / SnapshotBackend / 对象存储上传下载 / PITR）

> **文档编号**：25（Phase 6 实施计划）。
> **时间**：2026-11-28 08:35–09:20（Asia/Shanghai）。
> **性质**：**只读规划**。本次唯一写入是本文件；未修改任何源码 / 测试 / `CMakeLists.txt` / `scripts/` / `build/`。
> **文档编号说明**：任务描述里的 `docs/整合/20_Phase5完成报告.md` 不存在——实际编号是
> **20 = Phase 4 完成报告**、**24 = Phase 5 完成报告**（本目录 `20_Phase4完成报告.md`、`24_Phase5完成报告.md`）。
> 本文以真实文件为准；`25` 是 Phase 6 计划的自然下一个编号。**实际完成报告编号为 `28`**
> （`26` 已被 Phase 6 现状盘点占用、`27` 已被 S6 可选 S3 适配说明占用）。
> **上游文档**：[`10_PortsAdapters具体改造方案.md`](10_PortsAdapters具体改造方案.md)（Phase 6 = 对象存储 Port 的目标草案，
> §2.5 SnapshotBackend / §2.6 ObjectStore / §5 Phase 6 / §6 测试矩阵 / §8 风险）、
> [`11_Phase1-6检查与剩余问题.md`](11_Phase1-6检查与剩余问题.md)（§5 Phase 5 状态、§6 Phase 6 缺口、§7.3 测试缺口、§9 下一步）、
> [`24_Phase5完成报告.md`](24_Phase5完成报告.md)（Phase 5 终态：46 target / 283 用例 / 61 API / wire / disk / 残余风险 R-P5-xx）、
> [`22_Phase5实施计划.md`](22_Phase5实施计划.md)（计划写法、DoD 表、分步回滚表、不改变项 U1–U9 的格式前例）、
> [`23_Phase5现状盘点.md`](23_Phase5现状盘点.md)（只读盘点写法前例）、
> [`09_系统总体框架与设计模式改造分析.md`](09_系统总体框架与设计模式改造分析.md)（ObjectStore 设计草案 §Phase 5）、
> [`20_Phase4完成报告.md`](20_Phase4完成报告.md)（Phase 4 最终树与 R-10/R-TH-07 等继承风险）。
> **输入源码/脚本（本次逐行或分段精读）**：`snapshot_store.h`（98 行）/ `snapshot_store.cpp`（552）、
> `snapshot_file.h`（51）/ `snapshot_file.cpp`（165）、`wal_log.h`（116）/ `wal_log.cpp`（608）、
> `wal_file.h`（96）/ `wal_file.cpp`（244）、`wal_record.h`（59）/ `wal_record.cpp`（81）、
> `file_util.h`（57）/ `file_util.cpp`（126）、`config.h`（93）/ `config.cpp`（197）、
> `startup.h`（55）/ `startup.cpp`（288）、`replica_builder.h`（158）/ `replica_builder.cpp`（468）、
> `replica_app.h`（327）/ `replica_app.cpp`（423）、`snapshot_service.h`（164）/ `snapshot_service.cpp`（458）、
> `tools/bustub-replica/main.cpp`（76）、`options.h`（83）/ `options.cpp`（245）、
> `scripts/linux/sync_archive_object_store.sh`（28）、`pitr_restore.sh`（48）、`pitr_truncate_wal.py`（91）、
> `backup_snapshot.sh`（114）、`backup_sql_snapshot.sh`（47）、`restore_snapshot.sh`（42）、
> `verify_backup.sh`（127）、`ci.sh`（212）、`scripts/phase5/verify_phase5.py`（592）、
> `scripts/linux/verify_phase5.sh`（313）、`check_layers.sh`（55）、`tools/raftctl/raftctl.cpp`（354）。
> **口径**：Phase 5 终态以 [`24_Phase5完成报告.md`](24_Phase5完成报告.md) 为准；本文"现状"数字均为
> 2026-11-28 08:3x 工作区只读实测（命令见附录 B）。Phase 6 的执行结果以
> [`28_Phase6完成报告.md`](28_Phase6完成报告.md) 为准（本文正文保留计划时点快照，差异见 §0.0）。
> **证据根（现状）**：`artifacts/ci/p5_s7/`（Phase 5 全量 CI/门禁）、`artifacts/ci/p5_s1_baseline/`（61 API / disk 25 文件哈希 / CLI flag）、
> `artifacts/backup-verify/`（CI 在线备份 e2e 的真实现场：`snap-12/MANIFEST`、`wal-000000001.log`、`CURRENT`）。

---

## 0.0 Phase 6 最终状态回填（2026-11-28 10:25 实施完成；11:19 S7 全量验证收口）

> 本计划正文保留 2026-11-28 09:20 的写作时点快照；本节是与最终代码/验证对齐的口径，
> 最终细节、证据与残余风险见 [`28_Phase6完成报告.md`](28_Phase6完成报告.md)。
> **计划中未交付的项不得按"已实现"表述。**

### 0.0.1 最终数字（2026-11-28，S7 全量验证）

| 项 | 本计划（写作时点） | 最终交付 |
|---|---|---|
| `ci.sh TARGETS` | 46 → 52 | **46 → 50**（+4：`object_store_test` / `snapshot_archiver_test` / `wal_archive_test` / `replica_archive_service_test`） |
| 新 gtest | 6 个 | **4 个**（合计 67 例：26 + 6 + 19 + 16）；`replica_builder_test` 17 → 20 |
| 每构建用例数 | 未定 | **353**（Linux；Windows 318 个编译用例） |
| CI 阶段 | 14 → 16 | **16**（+`p6 static gate` +`p6 pitr e2e`）；quick 7 → **9** |
| `ReplicaConfig` 字段 | 27 → 31 | **27 → 28**（仅追加 `archive_prefix`；`object_store_uri` 从"非空即 error"改为"格式校验 + 启用"） |
| PITR 形态 | C++ `bustub-pitr` + `pitr_planner` + `--target-time` | **Python 工具链**：`pitr_restore.sh`(217) + `pitr_truncate_wal.py`(527) + `pitr_test.py`(1114，15 例 e2e）；**无 `bustub-pitr`、无 `--target-time`** |
| 归档器形态 | 后台线程 + interval/退避/journal/Stats | **同步无状态服务**（`ReplicaArchiveService::ArchiveNow()`）；无后台线程、无 interval、无指标 |
| SnapshotBackend | Port + `LocalSnapshotBackend` + `ObjectStoreSnapshotBackend` | **未交付**；`SnapshotArchiver` 直接只读 `SnapshotStore` 目录 + `ReplicaArchiveService` 编排 |
| S3 | 可选 Adapter（默认 unsupported，预留开关） | **纯占位**：`BUSTUB_ENABLE_S3` 默认 OFF；ON 只编译 `s3-placeholder`（全部 I/O unsupported）；无 SDK/网络/凭据 |
| `/metrics` 名称 | 60 → 65（+5 对象存储指标） | **未新增**（注册集与 Phase 5 一致；e2e 抓取 64 个 serie 名称逐名一致） |
| 门禁脚本 | `scripts/phase6/verify_phase6.py` | **`scripts/linux/verify_phase6.sh`**（静态 4 项 + 4 单测 + PITR e2e） |
| 回滚证据 | `artifacts/rollback/p6_sN_*` | **未落地**；实际回滚点 = `%TEMP%\p6_s6_backup\`（33 文件 + SHA256 清单）等（非持久，见 28 §13） |
| `replicationd` 迁移 | Phase 6 项 | **未迁移**；只加配置解析 + "不运行归档服务" warning |

### 0.0.2 PITR 现状修正（最重要）

- `26_Phase6现状盘点.md` §4.6 的 **P0-1/P0-2/P0-3 已修**：`WLS1` 段头 magic、快照 `snap-<N>/` 布局、
  `hard_state`（HST1，term = max(快照 last_term, WAL max term)，voted_for=-1）；另修 **P1-1**（最后 index
  精确 == target，归档提前结束 exit 7）与 **P1-3**（段头 CRC / 记录 CRC / 段连续性）。
- 仍然成立/未做：`target == snapshot_index` 仍拒绝（exit 4，`test_target_equal_snapshot_rejected` 锁定）；
  无 `--target-time` / `PITR_TIMELINE`；PITR 脚本只读**本地目录**归档（对象存储→本地需 C++ 
  `ReplicaArchiveService::FetchSnapshot/FetchWal`，**无 CLI**）；无 C++ `bustub-pitr` 工具；
  单节点归档假设仍在；无 retention。

### 0.0.3 S3 口径

- 仅"编译开关 + 接口占位"：默认 `BUSTUB_ENABLE_S3=OFF`；`MakeS3ObjectStore("s3://...")` 返回 `nullptr` +
  `unsupported:`；`=ON` 只得到 `s3-placeholder`（所有 I/O 显式失败）。**不引入 AWS/curl/openssl SDK、
  不联网、不读凭据**。
- `MakeObjectStore("s3://...")` 行为不变（`nullptr` + unsupported）；`ValidateConfig` 对 `s3://` 只做语法校验，
  真正失败发生在 Builder（`ReplicaBuildFailure::kObjectStore`，fail-fast，不静默）。
- 任何"支持 S3/OSS / 云端对象存储可用 / `BUSTUB_ENABLE_S3=1` 即启用"的声称都不成立（与 doc27 §6 一致）。

### 0.0.4 数据面不变量（最终复核）

- disk 25 文件 **25/25 sha256 不变**；`ReplicaServer` **65 公有声明 / 61 兼容 API 逐字不变**；
  `tools/bustub-replica/main.cpp` **76 行不变**；根/`test`/`tools` CMake 未改；wire 编解码未动。
- 以上由 `scripts/linux/verify_phase6.sh --static-only` 复核（实测 **PASS，4 组 / 7 条断言**）。

---

## 0. 结论（先看 12 条）

> **最终执行口径见 §0.0**：以下 12 条是计划时点的设计结论；其中"SnapshotBackend / 后台线程 /
> `bustub-pitr` / 31 字段 / 52 target / 65 指标"均已按 §0.0 修正，阅读时以 §0.0 与
> [`28_Phase6完成报告.md`](28_Phase6完成报告.md) 为准。

1. **Phase 6 = 对象存储"旁路镜像 + 恢复"能力，不是重写快照写路径**：新增 `ObjectStore` Port、
   `LocalObjectStore`、`SnapshotBackend` Port（`LocalSnapshotBackend` / `ObjectStoreSnapshotBackend`）、
   `SnapshotArchiver`（后台归档线程）、WAL 归档读取/截断（`wal_archive`）、PITR 规划与工具（`bustub-pitr`），
   以及脚本/门禁/测试。**Raft 算法、apply 路径、wire、disk 格式全不动**。
2. **为什么数据面不直接写远端**：`snapshot_store.h/.cpp`、`wal_log.h/.cpp`、`wal_record.h`、`snapshot_file.*`、
   `hard_state.*`、`wal_storage.h` 等 **25 个文件在 Phase 5"disk 格式冻结清单"内**（`artifacts/ci/p5_s1_baseline/disk_format.sha256`，
   `scripts/phase5/verify_phase5.py:396-400` 逐哈希校验）；`ReplicaServer` 的 **61 个兼容 API / 65 条公有声明也冻结**，
   而把远端后端接进 `SnapshotService` 的唯一现成入口是 `ReplicaServer::SetSnapshotStore(SnapshotStore*)`（签名冻结）。
   因此 Phase 6 采用**零改动适配 + 旁路归档**：`SnapshotStore` 继续本地代目录，`SnapshotArchiver` 只读已发布代上传；
   PITR 工具负责下载与物化。这样 Phase 5 的 25 文件哈希门禁可以**继续 25/25 PASS**，不会为 Phase 6 破 `disk` 承诺。
   （若 lead 一定要"数据面直写对象存储"，见 §5.4 的 Plan B 与 §11.2 D2——需要 **Phase 5 门禁 rebaseline**，本文不默认。）
3. **现状盘点关键数字（本次实测）**：全仓 `ObjectStore`/`SnapshotBackend` 代码 = **0**；`object_store_uri` 的代码引用只有 **3 处**
   （`config.h:86-87` 字段、`config.cpp:185-187` 解析、`startup.cpp:269-272` **非空即 error**）＋ 2 处注释（`config.h:86`、`startup.h:45`）；
   对象存储只有 **1 个外部 CLI 脚本**（`sync_archive_object_store.sh`，28 行，rclone→aws s3→rsync 三级回退，无测试、不在 CI）；
   本地快照备份有 3 个脚本 + 1 个 CI e2e（`backup_snapshot.sh` / `restore_snapshot.sh` / `backup_sql_snapshot.sh` / `verify_backup.sh`，**CI 中 PASS**）；
   PITR 有 2 个脚本（`pitr_restore.sh` 48 行 + `pitr_truncate_wal.py` 91 行），**不在 CI、无 e2e**。
4. **盘点发现 1（P0 级正确性）**：`pitr_truncate_wal.py:44` 把 **segment 头** magic 校验成 `b"WALR"`，而当前
   `wal_log.cpp:32` 写的是 `kSegmentMagic = 0x31534C57`（字节 `WLS1`，见 `wal_log.cpp:287`）；
   现场证据 `artifacts/backup-verify/node0/wal/wal-000000001.log` 的 `od` 前 4 字节就是 `W L S 1`。
   → **现有精确 PITR 脚本与现行 WAL 段格式不一致**（段头校验必失败）。Phase 6 必须修（S6），并用"真实 WalLog 段"做 golden 测试。
5. **盘点发现 2（P1 级加固点）**：`wal_log.cpp` 在段头 offset 16 写入 `Crc32(前 16 字节)`，但 `ScanDirectory`（`:175-186`）
   **只校验 magic/version，不校验段头 CRC**；`pitr_truncate_wal.py` 也不校验。Phase 6 的 `wal_archive` 读取器要校验
   段头 CRC + 每条记录 CRC，并要求"归档段必须完整"（拒绝半截段），用交叉测试证明与 `WalLog` 写出的字节一致。
6. **接口设计主线**：`ObjectStore` 是"极简 Port"——`Put / PutFile / Get / GetFile / Exists / List / Delete / Uri / Kind`，
   统一 `bool + std::string *error`、**不抛异常**、**not-found 可与真错误区分**（`not found:` 前缀 + `IsObjectNotFound`）、
   `Exists` 用"调用成功 + 出参 exists"避免 tri-state 歧义、`Delete` 幂等、`Put` 原子发布。
   URI 是唯一权威（`file:///abs/root` / `s3://bucket/prefix`），**bucket 从 URI 解析、不单独设字段**（避免 Phase 5 教训 R-P5-01 的双配置源）。
7. **`SnapshotBackend` 的集成点**：接口**镜像 `SnapshotService` 实际用到的 5 个 `SnapshotStore` 方法**
   （`Save` / `SaveFromFile` / `LatestStatePath` / `LatestIndex` / `Directory`，见 `snapshot_service.cpp:61,70,75,87,116,119,123,322,418`）
   + 只读管理方法（`Load` / `GenerationCount` / `SizeBytes` / `CleanupBroken` / `Kind`）。
   `LocalSnapshotBackend` = 零改动包装现有 `SnapshotStore`；`ObjectStoreSnapshotBackend` = 组合本地后端 + `ObjectStore`
   （上传/下载/远端索引/归档清单）。Phase 6 的调用方是 **Archiver（上传）与 PITR 工具（下载）**；
   `SnapshotService`/`SnapshotStore` 零改动（Plan B 才改，见 §5.4）。
8. **归档布局与元数据**：对象键空间 `<prefix>/node-<id>/{snapshots/snap-<idx>/{MANIFEST,state.bin,ARCHIVE_META}, wal/wal-<start>.log(+.META), meta/PITR_TIMELINE}`；
   完整性用 **CRC32 + size**（与仓库既有 `state_crc` 同多项式，`backup_snapshot.sh` 的 python `zlib.crc32` 已验证互认），
   不引入新加密/哈希依赖；`PITR_TIMELINE` 是"时间 → 索引"的唯一映射来源（见 §7.4 的粗粒度边界语义）。
9. **配置**：`ReplicaConfig` **27 → 31 字段**（只追加 4 个：`object_store_prefix` / `object_store_sync_interval_ms` /
   `object_store_timeout_ms` / `object_store_verify`）；`object_store_uri` 从"非空即 error"变为"空=关闭；合法 URI=启用；非法=error"；
   **凭据只从环境变量读**（`AWS_*` 族），不进配置文件、不进日志；S3 **默认 unsupported 且 fail-fast**（"S3 仅可选"的落地口径：接口留位、实现不做、绝不伪造就绪）。
10. **PITR 诚实语义**：`--target-index` = 精确按记录截断；`--target-time` = **只能解析到"归档段边界"**（WAL v1 记录没有时间戳，
    disk 冻结不能加；只能利用"段在 T 时刻前已被归档 ⇒ 段内记录都 ≤ T"这一安全性），因此**不声称秒级 RPO / 任意时间点**。
    快照选择只按 `snapshot_index ≤ target_index`（快照内容是指标处的确定性状态，与归档时间无关）。
11. **交付面与执行**：新增源码/头 **15 个**（其中 `.cpp` 7 个）+ 新工具 `tools/bustub-pitr/` **4 个** + 新测试 **6 个** + 新脚本/门禁 **2 个**；
    修改 **17 个**（源码/构建/工具 12 + 脚本 3 + 既有测试扩写 2，见 §8.2；`main.cpp` 与根 `CMakeLists.txt` **不改**）；
    `ci.sh TARGETS` **46 → 52**；执行 **S0–S7 共 8 步**（估 9.5–10 人日，串行为主）。
12. **不能声称**：真实 S3/OSS 可用、秒级 PITR、数据面直写对象存储、"生产级备份恢复"、跨节点一致时间点、
    Windows PITR e2e。Phase 6 的完成判定用本文 §0.1 的 P6-D1–D10，而不是"接口写完"。

### 0.1 DoD 门禁（Phase 6 完成判定，全部满足才签字）

| # | 门禁 | 判据（可执行） |
|---|---|---|
| P6-D1 | ObjectStore/LocalObjectStore | `object_store_test` 全绿：URI 解析、key 安全、Put/Get/List/Exists/Delete、原子覆盖、损坏检测、not-found 语义 |
| P6-D2 | SnapshotBackend | `snapshot_backend_test` 全绿：`LocalSnapshotBackend` 与 `SnapshotStore` 行为等价；`ObjectStoreSnapshotBackend` 上传/下载/清单/幂等 |
| P6-D3 | WAL 归档与读取 | `wal_archive_test` 全绿：段头 CRC、记录 CRC、半截段拒绝、`TruncateTo` 后 `CURRENT` 可被 `WalLog::Open` 接受（**与真实 WalLog 段交叉**） |
| P6-D4 | 归档器 | `snapshot_archiver_test` 全绿：快照/WAL 上传、幂等、失败不影响主流程、`Stop()` join、`interval=0` 关闭 |
| P6-D5 | 配置 | 31 字段只追加；14 旧字段逐字不变；坏 URI → `--check-config` exit 2；旧 golden 10 组不回退；credentials 不在配置/日志 **（最终：28 字段 = 27 + `archive_prefix`）** |
| P6-D6 | PITR e2e | `scripts/linux/verify_pitr.sh` PASS：3 节点 → 快照+归档 → 停 → `bustub-pitr restore --target-index K` → 单节点启动 → `≤K` 可见、`>K` 不可见；`--target-time` 边界不越界 **（最终：`pitr_test.py` 15 例 e2e；无 `bustub-pitr` / `--target-time`）** |
| P6-D7 | 回归 | 既有 **46 target** 全绿（最终 TARGETS = **50**）；`verify_p4.sh 10/10`、`verify_p5.sh 6/6`、`verify_backup.sh` PASS；61 API / wire / disk **25 文件**逐哈希不变；Builder 公有 API 与 B0–B10 顺序不变 |
| P6-D8 | sanitizer/覆盖率 | ASan 0、TSan **0 race（含 Archiver 线程）**、UBSan 0、Valgrind 0 error/0 leak；`src/replication` 行覆盖率不低于 Phase 5 的 83.7% |
| P6-D9 | Windows | reconfigure + 重建 0 error/0 warning；6 个新测试（POSIX 专属用例按既有口径 `#if !defined(_WIN32)`）；`bustub-pitr --help` 可运行；PITR e2e 仅 POSIX（诚实登记） **（最终：4 个新测试、50 个 test exe；`bustub-pitr --help` 项不适用——无该工具）** |
| P6-D10 | 文档/证据 | 本文 + `28_Phase6完成报告.md` + `00_总纲`/`11` 回填；`python3 scripts/lint_docs.py` PASS；`artifacts/ci/p6_s7/SUMMARY.md` 落盘 |

---

### 0.2 与任务要求（1–11 项）的章节映射

| 任务要求 | 本文位置 |
|---|---|
| 1) Phase 6 目标/边界（ObjectStore Port + LocalObjectStore + ObjectStoreSnapshotBackend + WAL/snapshot 上传下载 + PITR；S3 仅可选） | §1（目标/边界/与 Phase 5 关系/设计原则）＋ §3–§7 的交付定义 |
| 2) 现有对象存储脚本与本地快照/WAL 接口盘点 | §2（脚本盘点 §2.1、`SnapshotStore` §2.2、`SnapshotFile`/`WalFile` §2.3、`WalLog` §2.4、配置/装配 §2.5、可复用面 §2.6、结论 §2.7） |
| 3) ObjectStore 接口设计（Put/Get/List/Delete/Exists/URI，错误语义） | §3（约束 §3.1、接口 §3.2、错误语义表 §3.3、线程契约 §3.4） |
| 4) LocalObjectStore 路径/URI/原子写/校验 | §4（URI §4.1、key 规则 §4.2、根布局/越界防护 §4.3、原子写 §4.4、读/损坏 §4.5、List/Exists/Delete §4.6、错误/并发 §4.7） |
| 5) SnapshotBackend 接口与 SnapshotStore 集成点 | §5（接口 §5.1、本地适配 §5.2、对象存储组合 §5.3、集成点表 §5.4、Archiver §5.5、远端布局/元数据 §5.6） |
| 6) 配置字段（object_store_uri/bucket/prefix/credentials 来源） | §6（字段表 §6.1、校验变更 §6.2、凭据来源 §6.3、`replicationd`/`--check-config` §6.4、CLI §6.5） |
| 7) PITR 流程（快照+WAL+目标时间恢复） | §7（语义 §7.1、上传侧 §7.2、恢复侧 §7.3、时间解析 §7.4、验收 §7.5、退出码 §7.6、与既有脚本关系 §7.7） |
| 8) 文件清单（新增/修改） | §8（新增 §8.1、修改 §8.2、不动 §8.3、CMake/CI/文档 §8.4） |
| 9) 测试清单（local store、snapshot backend、PITR e2e、S3 skip） | §9（单元 §9.1、e2e/脚本 §9.2、S3 skip §9.3、sanitizer/Windows §9.4、数据隔离 §9.5、CI 明细 §9.6） |
| 10) 分 6–8 步执行顺序/写范围/验收/回滚 | §10（总表 §10.1、S0–S7 明细 §10.2–§10.9、并行判定 §10.10；正文 8 步） |
| 11) 风险与不改变项（wire/disk/61 API/Phase 5 builder） | §11（不改变项 P6-U1–U10 §11.1、风险 P6-R01–R15 §11.2、待决 D1–D6 §11.3、不能声称 §11.4） |

---

## 1. Phase 6 目标与边界

### 1.1 目标（DoD 定义）

| # | 交付物 | 验收定义（可执行） | 不包含 |
|---|---|---|---|
| 1 | `ObjectStore` Port | 接口 + URI 解析 + 工厂 + 错误语义（§3）；`kind` 可辨识；`LocalObjectStore` 落地；S3 明确 unsupported | 不引入 AWS/OSS SDK；不做网络 I/O 的单元测试 |
| 2 | `LocalObjectStore` | `file:///abs/root` 命名空间；key 安全校验；临时文件 + fsync + rename 原子发布；覆盖写；CRC/size 校验；Windows 可构建 | 不做远端对象存储的并发锁/多写者协议 |
| 3 | `SnapshotBackend` | 接口 + `LocalSnapshotBackend`（零改动包装 `SnapshotStore`）+ `ObjectStoreSnapshotBackend`（上传/下载/清单/时间线） | 不接管 `SnapshotService` 的写路径（Plan B 才做） |
| 4 | WAL/snapshot 上传 | `SnapshotArchiver` 后台线程：新快照代、已归档 WAL 段自动上传；幂等；失败退避；`Stop()` 干净 | 不上传活动 WAL 段；不做连续 WAL 流式同步 |
| 5 | PITR 从对象存储恢复 | `bustub-pitr list/upload/restore`；快照 + WAL 截断 + 目标索引/时间；e2e 脚本；退出码契约（§7.6） | 不做秒级时间点；不做跨节点一致性时间点；不做在线"自动 failover 到恢复点" |
| 6 | 配置 | 4 个新字段追加；URI 校验；`--check-config` 行为；凭据来源（env）；S3 fail-fast | 不做配置热更新；不做多 bucket 多集群路由 |
| 7 | 测试/门禁/文档 | 6 个新 gtest + PITR e2e + P6 门禁脚本；`ci.sh` 52 target；本文 + 完成报告 | 不重跑/不重写 Phase 5 证据 |

### 1.2 边界：必做 / 可选 / 出界

| 类别 | 项 | 说明 |
|---|---|---|
| **必做（IN）** | `ObjectStore` Port + `LocalObjectStore` | 外部接口稳定，S3 之后只是加 Adapter |
| **必做（IN）** | `SnapshotBackend` + `LocalSnapshotBackend` + `ObjectStoreSnapshotBackend` | 上传/下载两个方向都走同一接口 |
| **必做（IN）** | `SnapshotArchiver`（快照 + 已归档 WAL 段） | 旁路线程，不进入 Raft/apply 锁 |
| **必做（IN）** | `wal_archive`（段读取/校验/按索引截断/CURRENT） | 修 PITR 格式不一致（§0 发现 1） |
| **必做（IN）** | `bustub-pitr`（list/upload/restore）+ `verify_pitr.sh` | PITR 的唯一 C++ 实现；脚本只做编排 |
| **必做（IN）** | 配置 4 字段 + 校验 + `--check-config` + env 凭据 | 禁止静默忽略（Phase 5 的既定原则） |
| **可选（OPT）** | `S3ObjectStore` | **默认不做**：`MakeObjectStore("s3://...")` 返回明确 unsupported + `ValidateConfig` error；预留 CMake 开关位 `BUSTUB_OBJECT_STORE_S3=OFF` 只写注释不实现 |
| **可选（OPT）** | `bustub-pitr prune` | 对象存储保留策略：Phase 6 **只增不删**；删/保留 N 代列 Phase 7 |
| **出界（OUT）** | 数据面直写远端（`SnapshotStore`/`SnapshotService` 改造） | 见结论 2；Plan B 仅在 lead 决策后单列 |
| **出界（OUT）** | `replicationd` 迁移到 Builder/Archiver | 仍是 Phase 7 项（R-P5-06 / R-P5-15；doc24 §10.1） |
| **出界（OUT）** | WAL 记录加时间戳 / 逐条时间索引 | disk 格式冻结（P6-U2）；时间目标只到段边界 |
| **出界（OUT）** | 大库流式快照 / 多部分上传 / 断点续传 | 单对象仍全量；状态快照本就是单体 `state.bin` |
| **出界（OUT）** | mTLS / 对象存储加密 / 多租户隔离 | 不在 Phase 6 |
| **出界（OUT）** | 指标注销句柄（R-TH-08）、SQL RPC 版本协商 | 与对象存储正交，Py 6 不夹带 |
| **出界（OUT）** | Windows 上的 PITR e2e | 脚本 POSIX-only；Windows 只跑单测与 `--help` |

### 1.3 与 Phase 5 的关系（唯一允许的可见变化清单）

Phase 6 **不重开装配层**：`ReplicaBuilder` 的公有 API、one-shot 语义、B0–B10 顺序、错误分类的**既有值**全部保持。
允许的变化只有下面 6 条，全部要登记进门禁与完成报告：

| # | 变化 | 位置 | 影响面 |
|---|---|---|---|
| C1 | `ReplicaConfig` 追加 4 字段（27 → 31） | `config.h` / `config.cpp` | `--check-config`、`replica_config_test`、`startup_test` |
| C2 | `object_store_uri` 从"非空即 error"改为"合法则启用" | `startup.cpp:269-272` | 语义变化，保留非法 URI 的 error |
| C3 | `ReplicaBuildFailure` 追加 2 个枚举值（`kObjectStore` / `kSnapshotBackend`） | `replica_builder.h` | 追加在枚举尾部，旧值不变；`replica_builder_test` 补 2 例 |
| C4 | `ReplicaOwnedRuntime` 追加 3 个成员（`object_store` / `snapshot_backend` / `archiver`） | `replica_app.h` | 声明顺序 = 析构契约，必须在尾部按文中顺序追加 |
| C5 | `/metrics` 名称集追加 5 个对象存储指标 | `replica_builder.cpp`（注册处）/ `snapshot_archiver.cpp` | 60 名称 → 60 + 5（Phase 6 证据需重拍名称集；**不改**旧 60 个） |
| C6 | 新工具/新 target/新 CI 阶段 | `tools/bustub-pitr/`、`tools/CMakeLists.txt`、`ci.sh` | 根 `CMakeLists.txt` **不动**；`main.cpp` **不动** |

> 明确不在 C1–C6 里的：`version.h` 版本号（§11.2 D5 决策，默认不动）、`replicationd` 的 CLI/配置（唯一例外见 §6.4）。

### 1.4 设计原则（Phase 6 的五条硬约束）

1. **旁路优先**：对象存储 I/O 不得出现在 Raft 锁内、不得阻塞 `Apply`/`AppendEntries`/快照安装；由独立 Archiver 线程做。
2. **frozen 优先**：能新增文件就不改既有文件；`disk 25` / `61 API` / `wire` 三条冻结线用门禁逐哈希守住。
3. **失败可观测且不致命**：对象存储不可用 = 计数 + 日志 + 下轮重试；节点继续服务；PITR 侧则明确失败退出码。
4. **幂等**：上传可重试（内容确定性 + 原子覆盖）；下载/物化可重跑（`.part` + rename）；`Delete` 幂等。
5. **诚实**：做不到的（S3、秒级时间点、跨节点一致点）在接口/配置/文档三处都明确说"不支持"，不伪造成功。

---

## 2. 现有对象存储脚本与本地快照/WAL 接口盘点（实测）

### 2.1 对象存储/备份/PITR 脚本盘点

| 脚本 | 行数 | 当前行为 | Phase 6 相关性 | 缺口 / 结论 |
|---|---|---|---|---|
| `scripts/linux/sync_archive_object_store.sh` | 28 | `rclone sync` →（target 为 `s3://` 且 `aws` 存在时）`aws s3 sync --delete` → `rsync -a --delete` 本地镜像；只接受 `--source/--target` | **对象存储唯一现存入口** | 外部 CLI 过渡方案：无 URI 规范化、无 ACL/前缀名空间、无清单/时间线、`--delete` 会删远端；C++ 侧零依赖；不在 CI、无测试 → Phase 6 由 `bustub-pitr upload` + Archiver 取代（脚本保留不删，文档标注 deprecated） |
| `scripts/linux/backup_snapshot.sh` | 114 | `raftctl --snapshot` 触发 leader 打快照 → 从本地 snapshot-dir 复制 `snap-<index>` → 用 python 校验 `MANIFEST` 的 `state_bytes`/`state_crc` → 写 `backup.meta`（format=1/snapshot_index/snapshot_bytes/source_snapshot_dir/created_at_utc/note） | 本地在线备份语义基线 | **只覆盖快照、不含 WAL**；RPO = 快照时刻；`backup.meta` 的字段可借鉴，但 Phase 6 归档清单用 key=value 独立格式（§5.6） |
| `scripts/linux/restore_snapshot.sh` | 42 | 读 `backup.meta` → 复制 `snap-<index>` 到目标 snapshot 目录；目标非空需 `--force` | 恢复侧语义基线 | 只做本地；无 WAL；无对象存储 |
| `scripts/linux/backup_sql_snapshot.sh` | 47 | 整目录 `cp -a` 到 `snapshot-<stamp>`，`--retain N` 轮转，写 `BACKUP_INFO` | 工程化参考 | 无 CRC 校验、无 WAL、按时间戳命名（与 `snap-<index>` 的代语义不同） |
| `scripts/linux/verify_backup.sh` | 127 | 3 节点 kv e2e：写 10 条 → 触发快照备份 → 备份后再写 → 用备份恢复单节点 → 校验"备份点状态可读、备份后写不可见" → 清理 | **CI `online backup` 阶段（PASS）** | Phase 6 回归必须保持 PASS；其"备份点语义"正是 PITR 的最小验收模型 |
| `scripts/linux/pitr_restore.sh` | 48 | 选 `snap-*` 中 ≤ target 的最大代 → `cp -a` 到 `OUT/snap` → 调 `pitr_truncate_wal.py` 生成 `OUT/raft` → 写 `PITR_INFO` → 打印启动命令 | PITR 本地版基线 | 只支持本地目录；**不在 CI**；参数 `--snapshot-archive/--wal-archive/--target-index/--output-dir` 可保留 |
| `scripts/linux/pitr_truncate_wal.py` | 91 | 解析 20B 段头 + 24B 记录头，只复制 `index ≤ target` 的记录，生成 `CURRENT`（`version=1/base_index/segment=`） | PITR 截断基线 | **P0 缺陷**：`:44` 段头 magic 校验成 `b"WALR"`，实际是 `WLS1`（§0 发现 1）；`:59` 记录 magic 校验 `WALR` 正确；不校验记录 CRC、不校验段头 CRC |
| `scripts/linux/ci.sh` | 212 | 14 阶段全量（build/unit/layer/docs/format/online-backup/p4/p5/stress/ASan/TSan/UBSan/Valgrind/coverage）；`TARGETS` 46 | Phase 6 要新增 target + 阶段 | **无对象存储/PITR 阶段**（`grep pitr ci.sh` 为空） |

### 2.2 `SnapshotStore`（v2 快照目录）接口盘点

`src/include/replication/snapshot_store.h`（98 行）是 Phase 6 唯一需要"适配"的本地快照接口：

| 方法 | 行 | 语义（实测） | Phase 6 用途 |
|---|---|---|---|
| `SnapshotStore(dir)` | h:41 | 目录；`snap-<index>/` 一代 | `LocalSnapshotBackend` 构造 |
| `Save(index, term, state, error)` | h:47 | 原子写一代（`snap-N.tmp` → fsync 文件 → fsync 目录 → rename → fsync 目录 → GC 旧代） | 后端接口方法（转发） |
| `Load(index, term, state, error)` | h:50 | 只认最新一代；损坏报错，不悄悄退回旧代 | `ObjectStoreSnapshotBackend` 读取内容用于上传/校验 |
| `SaveFromFile(index, term, state_path, error)` | h:53 | 从已写好的文件发布一代（1 MiB 块流式、CRC32、原子发布） | 后端接口方法（转发）；也是恢复侧物化的参考实现 |
| `LatestStatePath(index, term, path, error)` | h:56 | 最新一代的 state 文件路径/大小（发送端按块读） | Archiver 上传入口（**关键**）；PITR 选代 |
| `LatestIndex()` | h:59 | 最新一代 index（0 = 无） | Archiver 水位判断 |
| `GenerationCount()` / `SizeBytes()` | h:62/65 | 保留几代 / 最新一代字节数（state+manifest） | 指标、PITR 校验 |
| `Directory()` | h:67 | 目录（`SnapshotService` 用它放 `take-*.bin`/`incoming-*.part` 临时文件） | 后端接口方法（转发） |
| `SetKeepGenerations(n)` | h:70 | 默认保留 2 代 | Archiver 场景可调 3 代（缓解"未上传就被 GC"风险，§10 R02） |
| `CleanupBroken()` | h:73 | 清理 `.tmp`/缺 MANIFEST 的目录 | Builder 已调用（`replica_builder.cpp:353`）；后端透传 |
| `SetFaultInjection(n)` | h:79 | 测试钩子：接下来 N 次 Save 失败 | 单测沿用（不暴露到 Port） |

**MANIFEST v2 格式（磁盘契约，不可变）**：`version=2`、`last_index`、`last_term`、`state_bytes`、`state_crc`（8 位十六进制，CRC32 覆盖 state.bin）。现场样例 `artifacts/backup-verify/backup/snap-12/MANIFEST`：`last_index=12 / last_term=3 / state_bytes=124 / state_crc=f073ccc1`。`state_crc` 与 python `zlib.crc32` 互认（`backup_snapshot.sh` 的校验脚本已在 CI 证明）。
**发布原子性**：`snap-N.tmp` → 写 state.bin/MANIFEST → `SyncDirectory(tmp)` → 旧的同代目录先删 → rename → `SyncDirectory(dir)` → `CleanupOlderThan(Scan())`；Windows 上 remove/rename 有 3×10 ms 重试（`snapshot_store.cpp:48-100`）。**这层语义 Phase 6 不改**。

### 2.3 `SnapshotFile`（v1，遗留）与 `WalFile`（单文件，遗留）

- `SnapshotFile`（`SNP1` 单文件，内容是"1..last_index 的日志前缀"）：`snapshot_file.h` 51 行 / `.cpp` 165 行；`bustub-replica` 的 owned runtime **不使用**（Builder 不调 `SetSnapshotFile`），仅旧测试/`replicationd` 可选路径。Phase 6 不碰。
- `WalFile`（`WAL1` 单文件，24B 头 + payload + CRC，每次 Append 后 fsync）：`replicationd` 在给 `--wal` 单文件时使用（`tools/replicationd/replicationd.cpp:381`）；`bustub-replica` owned runtime 用 `WalLog`（`replica_builder.cpp:345`）。Phase 6 的归档只针对 "分段 WAL 目录 + archive-dir" 组合；`WalFile` 不在 PITR 范围（配置层警告：`data_dir` 优先于 `wal_path`，`startup.cpp:232-234`）。

### 2.4 `WalLog`（分段 WAL）接口与归档语义盘点

| 项 | 实测 | Phase 6 相关性 |
|---|---|---|
| 段文件 | `<dir>/wal-<start_index>.log`；20B 段头：magic `WLS1`（`wal_log.cpp:32`）、version 1、`start_index`（offset 8）、`base_term`（offset 12，当前恒 0）、`crc32`（offset 16，覆盖前 16B，`:293` 写入） | `wal_archive` 读取器必须按同一布局解析；**交叉测试**证明字节一致 |
| 记录 | 24B 头 magic `WALR`（`wal_record.h:35`）+ payload + CRC32；`wal::ParseRecordHeader` / `DecodeRecord` 已提供 | 复用（`wal_record.h` 属于 25 文件冻结清单，不能改；只调用） |
| `CURRENT` | `version=1` / `base_index=<N>` / `segment=<start>:<绝对路径>`（`wal_log.cpp:109-117`）；`LoadManifest` 只读 `base_index`（`:92-107`）；`ScanDirectory` 扫 `wal-*.log` 重建段表（`:158-203`） | PITR 输出必须生成同格式 `CURRENT`（PITR 用 `base_index=snapshot_index`，段行写 OUT 绝对路径） |
| 归档触发 | 只在 `TruncateBefore(index)`（快照压缩后回收）时：对"整段 ≤ index 且非活动段"先 `create_directories(archive_dir_)` → `copy_file`（已存在则跳过）→ 失败则**不删段**、返回 false；成功后再 `remove` 本地段（`wal_log.cpp:549-604`） | Archiver 只扫描 `archive_dir`（其中文件是"已封存段"），不碰活动段 |
| 缺口 | 归档文件**无清单/无 CRC 记录/无时间戳**；`copy_file` 无 fsync；归档目录无原子发布；活动段永不归档；`TruncateBefore` 的 `base_index_` 前移发生在归档成功之后（正确） | Phase 6 用"扫描校验 + `.META` + `PITR_TIMELINE`"补齐，**不改 `wal_log.cpp`** |
| 段头 CRC | 写入了，但 `ScanDirectory` 只查 magic/version（`wal_log.cpp:175-186`），不校验 offset 16 的 CRC | `wal_archive` 读取器校验它（P1 加固，§0 发现 2） |

### 2.5 现有配置/装配面对对象存储的现状

| 项 | 实测 | 位置 |
|---|---|---|
| 字段 | `ReplicaConfig::object_store_uri`（注释"Phase 6 预留：Phase 5 非空即拒绝"） | `config.h:86-87` |
| 解析 | `key == "object_store_uri"` → 赋值；`replicationd --config` 可读 | `config.cpp:185-187` |
| 校验 | 非空 → `errors.push_back("object_store_uri is reserved for Phase 6")`（**fail-fast，不静默忽略**） | `startup.cpp:269-272` |
| 使用 | 全仓 **0 处**（Builder/App/工具都不读） | grep 实测 |
| 工具 | `bustub-replica` 无对象存储 flag；`replicationd` 无；`raftctl` 有 `--snapshot`（备份触发） | `options.cpp` / `raftctl.cpp:43,139,277-303` |
| 配置 golden | `--check-config` 10 组 golden：2 合法 exit 0 / 8 非法 exit 2（Phase 5 S2/S7 证据） | doc24 §3.2 |

### 2.6 集群/工具链可复用面（Phase 6 直接复用，不重造）

- `bustub-sql-client --ports P1,P2,P3 --sql "..."`：PITR e2e 的 SQL 读写与断言入口（`tools/bustub-sql-client/main.cpp:54-72`）。
- `raftctl --snapshot`：e2e 中触发"立即打快照 → 触发 WAL 归档"（`raftctl.cpp:277-303`）。
- `verify_backup.sh`：快照恢复点语义的既有 CI e2e，Phase 6 回归基线。
- `verify_phase5.sh`：3 节点进程级 e2e 模板（readyz/metrics/kill follower/重启追平）。
- `snapshot_store.cpp` 的原子发布/Windows 重试、`file_util` 的 `WriteFileAtomic/SyncDirectory/SyncFile`：`LocalObjectStore` 直接复用（`file_util.h` **不在** 25 文件冻结清单内，但本计划仍不改它，只调用）。

### 2.7 盘点结论（8 条）

1. 对象存储能力当前是**脚本级外部 CLI**，C++ 进程内零依赖；`object_store_uri` 是唯一预留接缝（字段 + key 解析 + fail-fast 校验）。
2. 本地快照接口（`SnapshotStore`）**天然适合做 `SnapshotBackend` 的适配对象**：已发布代是不可变目录，读侧方法无锁外副作用（除 `latch_`）。
3. WAL 归档只有"回收时复制整段"的最小语义；**归档事件的时间/完整性信息全部缺失** → PITR 清单与时间线必须由新层补齐。
4. **PITR 精确截断脚本与现行段格式不一致**（§0 发现 1），当前 PITR 链路实际不可用；Phase 6 必须修 + 加回归。
5. 备份脚本生态（backup/restore/verify）可复用其**语义与元数据风格**（`backup.meta` 的 key=value、CRC 校验），但对象存储侧需要新的归档清单/时间线格式。
6. CI 只有"在线快照备份"阶段，**没有 PITR/对象存储阶段**；Phase 6 的 e2e 必须新增 CI 阶段且不能拖垮时长（现有 1025 s 已超预算）。
7. Phase 5 冻结线（61 API / disk 25 文件 / wire）决定了 Phase 6 **不能改数据面**，只能旁路；这也降低了 Raft 正确性风险（不触碰锁序/线程契约）。
8. `bustub-replica` 的 owned runtime 已经集中创建 `WalLog`（含 `SetArchiveDir`）、`SnapshotStore`、`HardState`（`replica_builder.cpp:343-357`），Archiver 的插入点非常明确（B4 之后、B7 之前创建对象，App/Builder 管理生命周期）。

---

## 3. ObjectStore 接口设计

### 3.1 设计约束

1. **Port 无异常**：所有方法 `bool` 返回 + `std::string *error`（可为 nullptr）；实现内部异常必须捕获并转换。
2. **not-found 可区分**：`Get/GetFile` 失败时 error 以固定前缀 `not found: ` 开头，`IsObjectNotFound(error)` 判定；其余都是真错误。
3. **存在性不歧义**：`Exists(key, bool *exists, std::string *error)` 的 bool 表示"查询调用成功"，`*exists` 仅在 true 时有效（避免"false 到底是查不到还是失败"的三态歧义）。
4. **幂等**：`Put` 同 key 覆盖（最后一次成功写赢）；`Delete` 不存在也成功；上传/下载重试安全。
5. **原子发布**：`Put/PutFile` 成功后对象完整（临时 → fsync → rename）；失败不得留下半个可见对象。
6. **URI 是唯一权威**：`scheme://...` 决定 Adapter 与根；`bucket` 只从 URI 解析（不设独立字段）；`prefix` 由 URI path + 可选追加前缀组成。
7. **流式**：`PutFile/GetFile` 1 MiB 块流式；`Get` 有限大小（默认 ≤ 256 MiB）防 OOM；不做多部分上传。
8. **线程模型**：同一实例可被多线程并发调用；实现内部用局部状态（LocalObjectStore 用唯一临时文件名），无全局锁；同 key 并发 Put 允许最后写赢。
9. **无盘格式泄漏**：接口不出现 `snap-`/`wal-`/`MANIFEST` 等业务字眼，对象布局由上层 `ObjectStoreSnapshotBackend` 决定。

### 3.2 接口定义（新增 `src/include/replication/object_store.h`）

```cpp
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace bustub::replication {

/** List 结果的一项。 */
struct ObjectInfo {
  std::string key;            ///< 相对 key（'/' 分隔，无前导 '/'
  std::uint64_t size{0};      ///< 字节数
  std::int64_t mtime_ms{0};   ///< Unix epoch 毫秒（不可用 = 0）
};

/** URI 解析结果：scheme 决定 Adapter；bucket 仅 s3 使用。 */
struct ObjectStoreUri {
  std::string scheme;      ///< "file" | "s3"
  std::string bucket;      ///< s3 专用；file 为空
  std::string root;        ///< file = 规范化绝对目录；s3 = ""
  std::string prefix;      ///< 归一化前缀（无首尾 '/'；空 = 无）
  std::string normalized;  ///< 规范化后的完整 URI（日志/证据用）
  auto IsLocal() const -> bool { return scheme == "file"; }
};

/** 解析 URI（纯字符串，不做 IO）；失败 false + error。 */
auto ParseObjectStoreUri(const std::string &uri, ObjectStoreUri *parsed, std::string *error) -> bool;

/** key 校验并归一化（拒绝绝对路径/'..'/反斜杠/控制字符/空段/超长）；失败 false + error。 */
auto ValidateObjectKey(const std::string &key, std::string *normalized, std::string *error) -> bool;

/** 上传/下载文件时的完整性信息（与 ARCHIVE_META 的 size/crc 对齐）。 */
struct ObjectFileInfo {
  std::uint64_t bytes{0};
  std::uint32_t crc32{0};
};

class ObjectStore {
 public:
  virtual ~ObjectStore() = default;
  ObjectStore(const ObjectStore &) = delete;
  auto operator=(const ObjectStore &) -> ObjectStore & = delete;

  virtual auto Kind() const -> const char * = 0;              ///< "local" / "unsupported"
  virtual auto Uri() const -> const std::string & = 0;        ///< 规范化 URI

  /** 整对象写入（原子覆盖）。 */
  virtual auto Put(const std::string &key, const void *data, std::size_t size, std::string *error) -> bool = 0;
  /** 本地文件流式上传（1 MiB 块；info 非空时回填 size/crc）。 */
  virtual auto PutFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info,
                       std::string *error) -> bool = 0;

  /** 整对象读取（大小上限 256 MiB）。 */
  virtual auto Get(const std::string &key, std::string *data, std::string *error) const -> bool = 0;
  /** 流式下载到本地（.part + rename；info 非空时回填 size/crc）。 */
  virtual auto GetFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info,
                       std::string *error) const -> bool = 0;

  /** bool = 查询调用是否成功；*exists 仅在 true 时有效。 */
  virtual auto Exists(const std::string &key, bool *exists, std::string *error) const -> bool = 0;

  /** 前缀列举（按 key 升序；prefix 空 = 全命名空间）。 */
  virtual auto List(const std::string &prefix, std::vector<ObjectInfo> *objects, std::string *error) const -> bool = 0;

  /** 删除（幂等：不存在也返回 true）。 */
  virtual auto Delete(const std::string &key, std::string *error) -> bool = 0;

 protected:
  ObjectStore() = default;
};

/** 工厂：按 URI 构造 Adapter；非法/不支持返回 nullptr + error（不抛）。 */
auto MakeObjectStore(const std::string &uri, std::string *error) -> std::unique_ptr<ObjectStore>;

inline constexpr const char *kObjectNotFoundPrefix = "not found: ";
auto IsObjectNotFound(const std::string &error) -> bool;

}  // namespace bustub::replication
```

### 3.3 错误语义表

| 方法 | 成功 | "对象不存在" | 失败（error 非空） | 幂等性 |
|---|---|---|---|---|
| `Put` | true，对象完整可见 | 不适用 | false（写/发布/目录失败） | 同 key 重写 = 全量替换 |
| `PutFile` | true + `info`（size/crc） | 本地源文件不存在 = false（普通错误） | false | 同 key 重传安全 |
| `Get` | true + data | false + `not found: <key>`（`IsObjectNotFound` true） | false（I/O/截断/超限） | 只读 |
| `GetFile` | true + 本地文件 + `info` | false + `not found: <key>` | false；失败不产生"半个目标文件"（`.part` 清理） | 重试安全 |
| `Exists` | true + `*exists` 真/假 | 不是错误（`*exists=false`） | false（查询失败） | 只读 |
| `List` | true + 有序列表（可空） | 空列表 + true | false（目录不可读等） | 只读 |
| `Delete` | true | true（不存在也算成功） | false（权限/占用） | 幂等 |
| `Put/PutFile` claim 失败 | — | — | error 文案含 `object store <kind> <op> <key>: <reason>` | 调用方可直接重试 |

**错误串前缀约定**（测试与日志都依赖）：`not found: `（not-found）、`object store <kind> <op> <key>: `（其余）。`Put` 失败不得把旧对象破坏（rename 语义保证）；`Get/PutFile` 失败不得让调用方误以为成功（不返回部分数据）。

### 3.4 线程与生命周期契约

- `ObjectStore` 对象由**调用方拥有**（Builder 在 `ReplicaOwnedRuntime` 里持有；`bustub-pitr` 在 `main` 里持有），Port 本身不管理线程、不缓存、不重试。
- Archiver 线程是唯一并发写者（每节点单写者）；`bustub-pitr` 是读侧离线工具（不同进程）。同 key 多写者只允许"最后写赢"，不提供分布式锁。
- 析构前必须停止所有使用它的线程（App 的 Stop 顺序保证 Archiver 先 join；见 §5.5）。

### 3.5 与 doc10 草案的差异（有意收敛）

doc10 §2.6 草案只有 `PutFile/GetFile`。Phase 6 扩为 7 个操作，理由：PITR 需要 `List`（远端代发现）、`Exists`（幂等上传/探测）、`Get`（小对象读 MANIFEST/时间线）、`Delete`（可选清理）、`Uri/Kind`（日志/门禁可辨识）。**`Put` 整对象写入**用于 MANIFEST/`ARCHIVE_META`/`PITR_TIMELINE` 这类小文本（避免为几百字节写临时文件）。

---

## 4. LocalObjectStore：路径 / URI / 原子写 / 校验

### 4.1 URI 语法与规则

| 输入 | 解析结果 | 说明 |
|---|---|---|
| `file:///abs/root` | scheme=file, root=`/abs/root`, prefix="" | POSIX 三斜杠 |
| `file:///abs/root/clusterA` | prefix=""，root 含 `clusterA` | 简单 |
| `file:///C:/bustub/store` | root=`C:/bustub/store`（Windows） | Windows 盘符形式；测试必须覆盖 |
| `s3://bucket/prefix` | scheme=s3, bucket, prefix | **默认 unsupported**（`MakeObjectStore` 返回 false + "s3 object store is not available in this build"） |
| ``（空） | 不合法（调用方先判空 = 关闭） | `ParseObjectStoreUri("")` → false |
| `file://relative/path`、`file:/abs`、`file://`（空路径） | 不合法 | 必须三斜杠 + 绝对路径 |
| 带 query/fragment（`?`/`#`）、含 `..` 段 | 不合法 | 避免歧义与穿越 |

**prefix 追加规则**：最终前缀 = `uri.prefix` + 可选 `config.object_store_prefix`（两段归一化后以 `/` 连接，空段省略）。`config.object_store_prefix` 只允许**追加**，不允许覆盖 URI（避免双配置源）。key 的完整对象 URI = `<normalized>/<prefix>/<key>`，用于日志/证据。

### 4.2 key 规则（安全第一）

合法 key 必须同时满足：
1. 非空、UTF-8/ASCII 可打印（拒绝 `< 0x20`、`\`）；
2. 用 `/` 分隔，**无前导 `/`、无尾随 `/`**；
3. 每段非空，且不是 `.` / `..`；
4. 单段 ≤ 255 字节，总长 ≤ 1024 字节；
5. 不得包含 Windows 保留字符/设备名（`<>:"|?*`、`CON/NUL/COM1..`）——即使跑在 Linux 上也拒绝，保证归档可跨平台搬运；
6. 归一化后不得改变语义（拒绝 `a//b`、`a/./b`、重复分隔符）。

`ValidateObjectKey` 是**纯函数**，单测覆盖每个拒绝分支；`ObjectStoreSnapshotBackend` 生成 key 时一律通过它，不拼裸路径。

### 4.3 本地根目录布局与越界防护

```text
<root>/                                   # file URI 的 root
  <prefix-1>/<prefix-2>/...               # URI prefix + config 追加前缀
    node-<id>/
      snapshots/snap-<idx>/{MANIFEST,state.bin,ARCHIVE_META}
      wal/wal-<start>.log{,.META}
      meta/{PITR_TIMELINE,ARCHIVE_MANIFEST}
  .bustub-object-store/tmp/<pid>-<seq>.tmp # 临时发布区（与对象同文件系统，保证 rename 原子）
```

防护措施：
- 组装路径后对**父目录**做 `weakly_canonical`，要求结果以 `canonical(root)` + 分隔符开头（Windows 大小写不敏感比较）；失败 = 拒绝（防 symlink 逃逸）。
- 若某级已存在且是**符号链接**，直接拒绝（不跟随）。
- `List` 使用 `recursive_directory_iterator` + `skip_permission_denied`，只返回 regular file，相对 key 用 `/` 归一化。
- 不跟随 `.bustub-object-store/` 内部临时文件（List 过滤隐藏目录）。

### 4.4 原子写流程（Put / PutFile）

```text
Put(key, data):
  1. ValidateObjectKey(key) -> canonical key
  2. staging = <root>/.bustub-object-store/tmp/<pid>-<seq>.tmp   (create dirs)
  3. 写 staging（WriteExact 全部字节）→ fflush → SyncFile
  4. target = <root>/<prefix>/<key>; create_directories(parent(target))
  5. Publish(staging, target):                         # Windows: MoveFileExW(REPLACE_EXISTING)
       POSIX   : rename(staging, target)                # 原子替换
       Windows : MoveFileExW(staging, target, MOVEFILE_REPLACE_EXISTING)
                 失败重试 3 次×10ms；仍失败则 remove+rename 兜底并记录
  6. SyncParentDirectory(target)                       # 目录项落盘（POSIX；Windows no-op）
  7. 任何一步失败：清理 staging，返回 false + error（旧 target 不被破坏）

PutFile(key, local_path, *info):
  1..2 同上；以 std::FILE* "rb" 打开 local_path（失败 = false）
  3. 1 MiB 块循环：读 → 更新 Crc32 累加 → 写 staging；EOF 后 fflush + SyncFile
  4..7 同上；*info = {bytes, crc32}
```

**校验**：`PutFile` 的 CRC 用仓库现有 `Crc32`（`replication/crc32.h`，与 `SnapshotStore` 的 `state_crc`、`backup_snapshot.sh` 的 `zlib.crc32` 同多项式）；上层把 `info` 写进 `ARCHIVE_META`，下载时用 `GetFile` 的 `info` 对比。
**幂等重试**：同 key 再 Put 全量替换；staging 文件名含 pid + 原子自增 seq，避免并发互相覆盖。

### 4.5 读 / 下载 / 损坏处理

- `Get`：`std::filesystem::file_size` 预检（> 256 MiB 拒绝）；`fopen/fread` 全量读；失败/短读 = false；`not found` 用 `exists()` 判定后返回带前缀错误。
- `GetFile`：写 `<dest>.part` → fflush + fsync → 校验（字节数、可选 CRC 与期望值对比由**调用方**做）→ `Publish(part, dest)`（同 §4.4）→ 失败删 `.part`。
- **损坏隔离**：`ObjectStoreSnapshotBackend` 下载后校验失败时，把目标改名为 `<name>.corrupt`（保留现场）并返回 false；不覆盖已有有效文件。

### 4.6 `List` / `Exists` / `Delete` 语义

| 操作 | 语义 | 边界 |
|---|---|---|
| `List(prefix)` | 递归列出 `prefix` 下 regular file；key 升序；`prefix=""` = 全命名空间 | 前缀不存在 = 空列表 + true；IO 失败 = false |
| `Exists(key)` | 查询调用成功 + `*exists`；`exists` = regular file（symlink 拒绝） | 父目录不存在 = `*exists=false` + true |
| `Delete(key)` | 幂等删除；不存在 = true | 目录/只读/占用 = false + error |

### 4.7 错误与并发

| 场景 | 行为 |
|---|---|
| 磁盘满 / 无权限 | false + error 带 errno 文案；staging 清理 |
| 目标被占用（Windows sharing violation） | 3 次 × 10 ms 重试后失败；日志记录（不刷屏） |
| 并发 Put 同 key | 两个 staging 各自 fsync；rename 原子 → 最后 rename 赢；不产生半对象 |
| 进程崩溃在 rename 前 | staging 残留（`.bustub-object-store/tmp` 下）；重启不清理也无害，`List` 不返回它；可选清理策略列 Phase 7 |
| 只读文件系统 | 构造/首次写失败；Archiver 只计数 |

### 4.8 可测点（对应 `object_store_test`）

URI 解析表 8 例、key 拒绝分支 10 例、Put/Get 二进制往返、覆盖写、大文件 `PutFile/GetFile`（≥ 2 MiB 多块 + CRC/尺寸）、`Exists` 三态、`List` 前缀/排序/嵌套、`Delete` 幂等、not-found vs 错误、symlink 逃逸、Windows 盘符 URI、`MakeObjectStore("s3://...")` 明确 unsupported。

---

## 5. SnapshotBackend 接口与 SnapshotStore 集成点

### 5.1 接口定义（新增 `src/include/replication/snapshot_backend.h`）

接口与 `SnapshotStore` 的**读/写/管理**三组方法一一对应（不多不少），这样 `LocalSnapshotBackend` 可以逐方法直转发、行为等价可在单测里逐项对拍：

```cpp
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace bustub::replication {

/**
 * 快照持久化 Port。
 * 本地实现 = SnapshotStore 适配器；对象存储实现 = 本地发布 + 远端镜像。
 * 方法集对齐 SnapshotService 实际使用的 SnapshotStore 子集（5 个）+ 只读管理方法。
 */
class SnapshotBackend {
 public:
  virtual ~SnapshotBackend() = default;
  SnapshotBackend(const SnapshotBackend &) = delete;
  auto operator=(const SnapshotBackend &) -> SnapshotBackend & = delete;

  virtual auto Kind() const -> const char * = 0;                  ///< "local" / "object-store"

  // 写（与 SnapshotStore 同签名/同语义）
  virtual auto Save(int last_index, int last_term, const std::vector<char> &state, std::string *error) -> bool = 0;
  virtual auto SaveFromFile(int last_index, int last_term, const std::string &state_path,
                            std::string *error) -> bool = 0;

  // 读
  virtual auto Load(int *last_index, int *last_term, std::vector<char> *state, std::string *error) -> bool = 0;
  virtual auto LatestStatePath(int *last_index, int *last_term, std::string *state_path,
                               std::string *error) const -> bool = 0;
  virtual auto LatestIndex() const -> int = 0;
  virtual auto GenerationCount() const -> std::size_t = 0;
  virtual auto SizeBytes() const -> std::uint64_t = 0;
  virtual auto Directory() const -> const std::string & = 0;

  // 管理
  virtual auto CleanupBroken() -> std::size_t = 0;

 protected:
  SnapshotBackend() = default;
};

}  // namespace bustub::replication
```

> `SetFaultInjection`、`SetKeepGenerations` 是测试/调优钩子，**不进 Port**（测试直接操作 `SnapshotStore`；Archiver 场景的保留代数由 Builder 通过 `SnapshotStore::SetKeepGenerations` 设置）。

### 5.2 `LocalSnapshotBackend`（零改动适配）

- 新文件 `local_snapshot_backend.{h,cpp}`：持有 `SnapshotStore *store_`（**借用**，调用方保证生命周期），每个方法一行直转发；`Kind()="local"`；`Directory()` 返回 `store_->Directory()`。
- 构造：`explicit LocalSnapshotBackend(SnapshotStore *store)`；`store == nullptr` 时所有方法失败并给 error（不 crash）。
- 复杂度 O(1)；无锁、无状态 → 单测只做"逐方法对拍 + nullptr 防御"。
- **不修改 `snapshot_store.h/.cpp` 一个字节**（25 文件冻结清单内，§11.1 P6-U2）。

### 5.3 `ObjectStoreSnapshotBackend`（组合：本地 + 远端镜像）

新文件 `object_store_snapshot_backend.{h,cpp}`，**持有** `LocalSnapshotBackend local_`（构造时传 `SnapshotStore*`）与 `ObjectStore *store_`（借用）+ `node_prefix_`（`node-<id>`）+ `verify_`：

```cpp
class ObjectStoreSnapshotBackend final : public SnapshotBackend {
 public:
  ObjectStoreSnapshotBackend(SnapshotStore *local, ObjectStore *store, std::string node_prefix, bool verify);

  // SnapshotBackend：全部转发 local_（数据面语义不变；Save/SaveFromFile 成功 = 本地发布成功）
  ...

  // 归档（上传）
  auto UploadLatest(std::string *error) -> bool;                    ///< 最新已发布代；幂等（远端已有且大小/CRC 一致则跳过）
  auto UploadGeneration(int index, std::string *error) -> bool;    ///< 指定代
  auto RemoteSnapshotIndexes(std::vector<int> *indexes, std::string *error) const -> bool;

  // 恢复（下载）
  auto DownloadGeneration(int index, const std::string &dest_snapshot_dir, std::string *error) -> bool;
  auto DownloadLatest(int *index, const std::string &dest_snapshot_dir, std::string *error) -> bool;

  // 时间线（PITR 时间目标）
  auto AppendTimeline(const PitrTimelineEntry &entry, std::string *error) -> bool;
  auto ReadTimeline(std::vector<PitrTimelineEntry> *entries, std::string *error) const -> bool;
};
```

**上传一代的步骤（`UploadGeneration`）**：

1. 校验本地代存在：`LatestStatePath` 只能拿最新代 → 指定代时读本地目录 `snap-<idx>/MANIFEST`（`LocalSnapshotBackend` 的 `Directory()` 已知）+ 校验 `last_index == idx`、`state_bytes == file_size`、`state_crc == Crc32(state.bin)`（用 `SnapshotStore` 既有布局，只读）。
2. `Put("node-<id>/snapshots/snap-<idx>/MANIFEST", manifest_bytes)`。
3. `PutFile(".../state.bin", local_state_path, &info)`；要求 `info.bytes == state_bytes`、`info.crc32 == state_crc`，否则返回 false（说明本地代在读取期间被改/损坏——正常不可能，防御性检查）。
4. `Put(".../ARCHIVE_META", meta_text)`（字段见 §5.6）。
5. `AppendTimeline({kind=snapshot, index, term, archived_at_ms, bytes})`。
6. 指标：`object_store_upload_total++`、`object_store_bytes_total += bytes`、`object_store_last_uploaded_snapshot_index = idx`。
7. 幂等：若远端 `snap-<idx>/state.bin` 已存在，先 `Exists` + 下载头部校验（或读 `.META`）→ 一致则直接返回 true（不重传）；不一致则覆盖（重传）。

**下载一代（`DownloadGeneration`）**：

1. `Get(".../snap-<idx>/MANIFEST", &text)`（not-found = 明确错误）。
2. 解析 MANIFEST（`version==2`、`last_index==idx`、`state_bytes`、`state_crc`）。
3. `GetFile(".../state.bin", dest_dir/".state.bin.part", &info)`；校验 `info.bytes == state_bytes`、`info.crc32 == state_crc`（`verify_` 打开时；默认 true）。
4. 若 `ARCHIVE_META` 存在：解析并再校验（size/crc/format/archive_time）；不一致 = 损坏。
5. 组装 `dest_dir/snap-<idx>/`：MANIFEST + state.bin → 目录 rename 发布（复用 `SnapshotStore` 的 tmp→rename 语义；**不覆盖已有有效代**，`--force` 才覆盖）。
6. 返回 idx/term；失败时 `.corrupt` 隔离现场（§4.5）。

**`RemoteSnapshotIndexes`**：`List("node-<id>/snapshots/")` → 按 `snap-<n>` 目录名解析整数 → 升序（忽略 `.tmp`/`.corrupt`）。**只依赖对象键名，不读内容**，所以便宜。

### 5.4 与 `SnapshotService` / `SnapshotStore` / `ReplicaServer` 的集成点

| # | 集成点 | 谁调用 | Phase 6 状态 | 说明 |
|---|---|---|---|---|
| I1 | 构造：`SnapshotStore` 本地 → `LocalSnapshotBackend` | `ReplicaBuilder::BuildOwnedRuntime`（B4 之后） | **做** | 借用同一 `SnapshotStore*`；零拷贝、零锁 |
| I2 | 读：`LatestIndex/LatestStatePath/GenerationCount` | `SnapshotArchiver`（每 tick） | **做** | 与 `SnapshotService` 读同一批只读方法；`SnapshotStore::latch_` 内很短 |
| I3 | 上传：`UploadLatest/UploadGeneration` | `SnapshotArchiver` | **做** | 只读本地已发布代 + 写远端；不改本地 |
| I4 | 下载：`DownloadGeneration/DownloadLatest` | `bustub-pitr restore` | **做** | 离线工具；输出标准 `snap-<idx>` 目录 |
| I5 | 时间线：`AppendTimeline/ReadTimeline` | Archiver / PITR planner | **做** | 唯一"时间 → 索引"来源 |
| I6 | 写路径：`SnapshotService::SetBackend(SnapshotBackend*)` | — | **不做（Plan B）** | 需要 `ReplicaServer` 新公有入口或改 `SetSnapshotStore` 签名 → 破 61 API；Phase 6 明确不碰 |
| I7 | 让 `SnapshotStore` 直接继承 `SnapshotBackend` | — | **不做（Plan B）** | 要改 `snapshot_store.h/.cpp` → 破 disk 25 文件哈希；仅当 lead 选 Plan B 才做，并同步 rebaseline Phase 5 门禁 |

**为什么 I6/I7 不做（决策依据）**：

- `SnapshotService` 的临时文件（`take-<idx>.bin`、`incoming-<idx>.part`）都放在 `store_->Directory()` 下，`InstallChunk` 的 `SaveFromFile` 是"本地文件 → 发布代"（`snapshot_service.cpp:322-324,418`）；对象存储化必须重写这条路径（远端分块上传/下载），风险与收益不成比例（Phase 6 的目标是"可恢复的归档"，不是"快照直接落对象存储"）。
- 若将来确需 I6，最小改动是：`SnapshotService` 增 `SetBackend()`（内部头，不破 61 API），但 `ReplicaServer` 没有新入口能传进去 → 仍需 Plan B（改 `SetSnapshotStore` 语义或让 `SnapshotStore` 实现 Port）。**登记为 Phase 6.5/7 项，不在本文范围。**

### 5.5 `SnapshotArchiver`（旁路归档线程）

新文件 `snapshot_archiver.{h,cpp}`（放 `src/replication/`，不依赖 `bustub_replica`，可独立单测）：

```cpp
struct SnapshotArchiverOptions {
  int interval_ms{1000};            ///< 0 = 不启动线程（显式关闭）
  std::string wal_archive_dir;      ///< WAL 归档目录（空 = 不上传 WAL，只上传快照）
  int node_id{0};
  int max_retry_backoff_ms{30000};  ///< 失败退避上限
};

struct SnapshotArchiverStats {
  std::uint64_t ticks{0}, snapshot_uploads{0}, wal_uploads{0};
  std::uint64_t upload_failures{0}, bytes_uploaded{0};
  int last_snapshot_index{0}, last_wal_index{0};
};

class SnapshotArchiver {
 public:
  SnapshotArchiver(ObjectStoreSnapshotBackend *backend, SnapshotArchiverOptions options);
  ~SnapshotArchiver();                       // 兜底 Stop()
  auto Start(std::string *error) -> bool;    // 建线程；interval_ms<=0 = 不启动（返回 true，Stats 可查）
  void Stop();                               // 幂等：置停止标志 + 唤醒 + join
  auto TickOnce(std::string *error) -> bool; // 测试/工具：同步跑一轮
  auto Stats() const -> SnapshotArchiverStats;
 private:
  void Run();                                // 循环：TickOnce → 按 interval/退避 sleep（条件变量可被 Stop 唤醒）
};
```

**Tick 一轮做什么（顺序固定）**：

1. **快照上传**：`backend->UploadLatest(&error)`；失败 → `upload_failures++`、按退避睡（不 spin）。
2. **WAL 上传**（`wal_archive_dir` 非空时）：扫描 `wal-*.log`；对每个"未上传"文件：
   a. `wal_archive::ScanSegmentFile` **严格校验**（段头 magic/version/CRC、每条记录 CRC、记录数与 `last_index`）——半截/坏段**跳过**（下一轮重试），不删本地；
   b. `PutFile("node-<id>/wal/<name>", path, &info)`；
   c. `Put(name + ".META", meta_text)`（§5.6）；
   d. `AppendTimeline({kind=wal, start, last, archived_at_ms, bytes})`；
   e. 本地 journal（`<wal_archive_dir>/.objectstore.index`，原子写）记录"已上传文件名 + size + crc"。
3. 更新 `Stats`；失败只记日志/指标，**不抛、不影响 Raft**。

**线程/生命周期契约**：
- Archiver 不持有 Raft/Server 指针；只借用 `ObjectStoreSnapshotBackend`（内部借用 `SnapshotStore`/`ObjectStore`）与 `wal_archive_dir` 字符串。
- `ReplicaApp` 的 Start 在 `server_->StartRaft()` + `SetMetrics` 之后启动（顺序 S4.5）；Start 失败（线程创建抛异常）→ `RollbackStart()` 先 `archiver.Stop()` 再走既有回滚。
- `Stop` 顺序：**archiver.Stop() → txn monitor join → HTTP → server.Shutdown**；每次 join 有上限（测试用 `WaitUntil`），Archiver 的 sleep 用条件变量保证 `Stop()` 在 ≤ 1 tick 内返回。
- 首次 tick 失败**不阻止 Start**（对象存储不可用不应让节点拒绝服务）；但配置了 URI 而 Archiver 线程创建失败 → Start 失败（fail-fast，避免"配了但静默没归档"）。

### 5.6 远端对象布局与元数据格式

**键空间（`<base>` = URI 前缀 + `config.object_store_prefix`）**：

```text
<base>/node-<id>/snapshots/snap-<idx>/MANIFEST
<base>/node-<id>/snapshots/snap-<idx>/state.bin
<base>/node-<id>/snapshots/snap-<idx>/ARCHIVE_META
<base>/node-<id>/wal/wal-<start>.log
<base>/node-<id>/wal/wal-<start>.log.META
<base>/node-<id>/meta/PITR_TIMELINE
```

**`ARCHIVE_META`（key=value；一代一份）**：

```text
format=1
node_id=0
snapshot_index=12
snapshot_term=3
state_bytes=124
state_crc=f073ccc1
archived_at_ms=1764300000123
source=snapshotstore-v2
```

**`wal-<start>.log.META`**：

```text
format=1
node_id=0
segment=wal-000000001.log
start_index=1
record_count=11
last_index=12
bytes=4096
crc32=1a2b3c4d
archived_at_ms=1764300000456
```

**`PITR_TIMELINE`（追加式；唯一时间→索引映射）**：

```text
format=1
snapshot index=12 term=3 archived_at_ms=1764300000123 bytes=124
wal start=1 last=12 archived_at_ms=1764300000456 bytes=4096
snapshot index=25 term=3 archived_at_ms=1764300060000 bytes=200
wal start=13 last=25 archived_at_ms=1764300061000 bytes=5000
```

规则：每次上传成功后**重写整个时间线文件**（`Get` 现有内容 → 追加行 → `Put` 原子替换；对象很小，数十行级别）；行序 = 上传序；`archived_at_ms` 用 `steady_clock` 不行（跨进程/重启无意义），用 `system_clock` UTC 毫秒（PITR 目标时间也用 UTC/毫秒解析，允许 ISO8601 输入）。

---

## 6. 配置字段（object_store_uri / bucket / prefix / credentials 来源）

### 6.1 字段追加表（27 → 31，只追加、顺序不变）

| # | 字段 | 类型 | 默认 | 语义 | 校验 |
|---|---|---|---|---|---|
| 28 | `object_store_uri`（已有字段，语义激活） | string | `""` | 权威 URI；空 = 关闭对象存储能力（Archiver 不启动、PITR 工具不用） | 空 OK；非空必须能 `ParseObjectStoreUri`；`file://` 必须绝对路径且可写探测；`s3://` 默认 error（unsupported） |
| 29 | `object_store_prefix` | string | `""` | 在 URI 前缀之后**追加**的命名空间（多集群/多节点隔离用） | 归一化（无首尾 `/`）；不允许 `..`/反斜杠；空 OK |
| 30 | `object_store_sync_interval_ms` | int | `1000` | Archiver 轮询间隔；`0` = 关闭归档线程（显式） | `>= 0`；`> 0` 时建议 100–60000（越界 warning） |
| 31 | `object_store_timeout_ms` | int | `5000` | 单次对象存储操作超时（LocalObjectStore 用文件 I/O 不强制；S3 Adapter 将来用） | `> 0`；`< 100` warning |
| 32 | `object_store_verify` | bool | `true` | 下载后校验 size/CRC；关闭只用于排障 | 布尔解析沿用既有 `ParseBool`（0/1/true/false） |

> **字段计数**：`object_store_uri` 是 Phase 5 已有的第 27 字段（不改名、不改位置），Phase 6 只在它后面**追加 4 个**字段（上表 #28–#31），合计 **27 + 4 = 31 字段**；旧 27 字段的相对顺序与语义不变。**不设 `object_store_bucket`**：bucket 从 URI 解析，避免双源（Phase 5 R-P5-01 的教训）；需要换 bucket 就换 URI（配置一行）。
> **凭据不是字段**：见 §6.3。

### 6.2 `ValidateConfig` 变更（`startup.cpp`）

| 规则 | 现在 | Phase 6 |
|---|---|---|
| `object_store_uri` 非空 | `error: "object_store_uri is reserved for Phase 6"` | 空 → 跳过；非空 → `ParseObjectStoreUri`：非法 = error；`file://` → 探测根目录可写（`ProbeWritableDirectory` 风格，不建业务子目录）；`s3://` → error `"s3 object store is not available in this build (Phase 6: LocalObjectStore only)"` |
| `object_store_prefix` 非空 + URI 空 | 不存在 | warning：`object_store_prefix 在没有 object_store_uri 时被忽略` |
| URI 非空 + `archive_dir` 空 | 不存在 | **warning**：`WAL archive is disabled: PITR will only restore to the latest snapshot` |
| URI 非空 + `snapshot_dir` 空 | 不存在 | error：`object_store_uri requires snapshot_dir (v2 store)` |
| `object_store_sync_interval_ms` | 不存在 | `< 0` = error；`0` + URI 非空 = warning（配置了对象存储但归档线程关闭） |
| 凭据 | 无 | 不校验（LocalObjectStore 不需要）；S3 若将来实现才检查 env（只报变量名，不报值） |

**兼容要求**：`--check-config` 10 组 Phase 5 golden 中，凡未设置 `object_store_uri` 的 9 组输出逐行不变（含 warning 文案）；唯一变化是"原来第 10 组（object_store_uri 非空 → error）"改为按 URI 合法性判定，测试拆成"合法 file URI → exit 0 / 非法 URI → exit 2 / s3 → exit 2"三组。

### 6.3 凭据来源（只从环境，不落盘、不进日志）

| 来源 | 支持 | 说明 |
|---|---|---|
| 配置文件 key=value | ❌ | `config.cpp` 的 unknown-key 会直接拒绝（`object_store_access_key` 之类不可能被静默接受） |
| CLI flag | ❌ | `--object-store-uri` 只传 URI（非敏感） |
| **环境变量** | ✅（唯一） | S3 将来实现时读：`AWS_ACCESS_KEY_ID` / `AWS_SECRET_ACCESS_KEY` / `AWS_SESSION_TOKEN` / `AWS_REGION`（或 `AWS_DEFAULT_REGION`）/ `AWS_ENDPOINT_URL`；`AWS_PROFILE` 走 SDK 链时再定 |
| 本地文件凭据（`~/.aws/credentials`） | ⏳ Phase 7（S3 Adapter 时） | Phase 6 不做 |
| 日志/错误串 | ❌ | 只允许出现**变量名**；单测断言 error 文本不含 secret 模式；`--check-config` 不打印 env 值 |

`LocalObjectStore` **完全不需要凭据**；`ReplicaConfig` 中也没有任何 secret 字段（审计点：grep `secret/access_key/password` 在 `config.h` 为空）。

### 6.4 `replicationd` / `--check-config` 行为

- `replicationd` 继续读 `--config`（key=value），`object_store_uri` 等 4 个 key 能被解析（`config.cpp` 新分支）。
- 但 `replicationd` **没有 Archiver**（未迁移 Builder，doc24 R-P5-06/R-P5-15）。为避免"配置了但静默不归档"，`replicationd` 启动前做显式检查：
  `if (!config.object_store_uri.empty()) { error: "object_store_uri is only supported by bustub-replica (replicationd is not migrated to ReplicaBuilder yet)"; exit 2; }`
  这是 Phase 6 **唯一**的 `replicationd` 行为变化（P6-U7 的明确例外，需 lead 确认，§11.2 D4）。
- `bustub-replica --check-config`：不启动服务、不建 Archiver、**不做对象存储网络 I/O**（`file://` 只做目录可写探测）。

### 6.5 CLI flags（`options.{h,cpp}`；`main.cpp` 保持 76 行）

| flag | 目标字段 | 说明 |
|---|---|---|
| `--object-store-uri <uri>` | `config.object_store_uri` | 新增；空 = 关闭 |
| `--object-store-prefix <prefix>` | `config.object_store_prefix` | 新增 |
| `--object-store-sync-ms <ms>` | `config.object_store_sync_interval_ms` | 新增；0 = 关闭归档线程 |
| `--object-store-verify <0/1>` | `config.object_store_verify` | 新增 |

15 个旧 flag 语义逐字不变；`MakeReplicaConfig` 只做"Options → config 字段"赋值（`options.cpp:166-189` 模式）；`main.cpp` 不动（仍 parse → Builder → App::Run）。`PrintUsage` 增加 4 行。

---

## 7. PITR 流程（快照 + WAL + 目标时间恢复）

### 7.1 恢复语义与保证（先讲清楚边界）

| 项 | 保证 | 不保证 |
|---|---|---|
| 恢复点 | `--target-index N`：恢复到 **exactly N**（截断 WAL 到 index N）；`--target-time T`：恢复到 **T 之前最后一个"完整已归档 WAL 段"的末尾**（段边界） | 不保证任意时间点；不保证秒级 RPO |
| 数据一致性 | 单节点：快照（index S ≤ N）+ WAL（S+1..N）重放 → 状态 = 该节点在 index N 的状态 | 不保证多节点同时刻一致（各副本独立归档，恢复只选**一个节点**的归档） |
| 完整性 | 下载的每个对象经 size + CRC32 校验；WAL 段逐记录 CRC；失败即拒绝恢复（exit 4） | 不做对象存储侧的静默纠正/重删 |
| 恢复后运行 | 恢复出的目录可直接 `bustub-replica --serve` 启动（单节点或按原 peers 重建集群；e2e 用单节点） | 不自动替换原集群、不做在线切流 |
| 目标时间解析 | 用 `PITR_TIMELINE` 的 `archived_at_ms` 选"≤ T 的最后归档事件"；段级安全（段在 T 前归档 ⇒ 段内记录都 ≤ T） | 记录级时间戳（WAL v1 无该字段，disk 冻结） |

### 7.2 上传侧流程（运行期）

```text
节点启动（--object-store-uri file:///... --archive-dir <dir>）
  └─ Builder B4：WalLog(SetArchiveDir) / SnapshotStore / HardState
  └─ Builder B4.5：ObjectStore + ObjectStoreSnapshotBackend + SnapshotArchiver（URI 非空时）
  └─ App.Start：server.Start → StartRaft → HTTP → SetMetrics → archiver.Start → txn monitor
       └─ 每 interval_ms：
            ① snapshot：LatestIndex 变化 → UploadLatest（MANIFEST+state.bin+ARCHIVE_META+timeline）
            ② wal：扫 archive_dir → 未上传段严格校验 → PutFile + .META + timeline + 本地 journal
            ③ 失败：计数 + 退避；不阻塞 Raft
  └─ 用户/运维触发快照（raftctl --snapshot 或自动 snapshot_interval_ms）→ 快照发布 → TruncateBefore 归档 WAL 段
       └─ 下一 tick 被 Archiver 上传（快照代在上传前不会被 GC：保留代数默认 2，Builder 在对象存储模式下设 3，见 §10 R02）
```

### 7.3 恢复侧流程（`bustub-pitr restore`）

```text
输入：--object-store-uri URL --node N (--target-index K | --target-time T) --output-dir OUT
 1. 解析 URI；构造 ObjectStore；检查 OUT（非空且无 --force → exit 2）
 2. 读 meta/PITR_TIMELINE；解析为 entries（snapshot/wal，含 archived_at_ms）
 3. 目标解析（§7.4）→ target_index（time 目标 = 安全段边界；index 目标 = 传入值）
 4. 选快照：RemoteSnapshotIndexes 中 max(idx ≤ target_index)：
      - 找到：DownloadGeneration(idx) → OUT/snap/snap-<idx>（校验 MANIFEST/CRC/META）
      - 没有：仅当 target_index 之前（含）的 WAL 从 start_index=1 开始完整覆盖时才允许"空快照"
              （生成空 OUT/snap/，base=0），否则 exit 3
 5. 选 WAL：List wal/ → 只保留 start_index ≤ target_index 的段；逐段严格校验；
      段内按 index ≤ target 截断（末段重写）；写 OUT/raft/CURRENT（base_index=snapshot_index）
 6. 校验：OUT/raft 用 wal_archive 重新扫描（段头 CRC/记录 CRC/首末 index）；OUT/snap 用 MANIFEST 校验
 7. 写 OUT/PITR_INFO 与 OUT/restore.meta（源 URI、target、snapshot_idx、wal 段数、时间线快照）
 8. 打印启动命令（不自动启动进程）：
      bustub-replica --id 0 --port <P> --peers <P> \
        --db OUT/bustub.db --raft-data OUT/raft --snapshot-dir OUT/snap \
        --hard-state OUT/hard_state.bin --serve
 9. 退出码 §7.6
```

**启动后为什么能恢复 SQL 状态**：`state.bin` 是 `SqlCommandStateMachine::SerializeToFile` 的 `SQP5` 格式（magic `SQP5` / version 5 / 请求结果 / 已完成事务 / **BusTub 数据库文件全量字节**，`sql_state_machine.cpp:679-746`）；`RestoreFromFile` 会把 DB 字节解出并 `RestoreDatabaseFromFile`（`:748-878`）。因此 PITR 的输出目录里 `bustub.db` 可以是空/不存在，启动时由快照重建 DB，再由 WAL 重放 `S..N` 的 SQL 命令。

**目标索引早于最新快照**：选 ≤ target 的最大快照（可能是更旧的代；远端保留所有代，不像本地只留 2 代——这是对象存储归档的价值）。
**gap 检测**：若快照 S 之后缺 `S+1..N` 的某个段（归档缺口），拒绝恢复并报缺口（不"跳过着恢复"）。

### 7.4 时间目标解析（粗粒度、偏保守）

```text
resolve_time(T):
  entries = ReadTimeline()                # 已按 archived_at_ms 升序
  last_wal = 最后一个 archived_at_ms <= T 的 wal entry
  if 不存在: return 无（exit 3 "no archived WAL before target time"）
  # 安全边界：该段在 T 之前已完整归档 ⇒ 段内所有记录都产生于 T 之前
  return last_wal.last_index
```

- 用**段末索引**而不是"下一段开头 - 1"，天然不越界（不会把 T 之后的记录纳入）。
- 代价：最多丢掉"最后一个归档段之后、T 之前"的记录 → 粗粒度 = `object_store_sync_interval_ms` + WAL 段封存时机；文档明确写"时间恢复是保守的段边界，不是秒级"。
- 快照选择仍按 `idx ≤ target_index`（与时间无关；快照是确定性状态，只要 S ≤ target 就安全）。
- 若 T 晚于所有归档事件：取最后一个 wal entry 的 `last_index`（即归档水位），并在 `PITR_INFO` 里写 `time_target_clamped=1`（诚实标注）。

### 7.5 恢复后验收（e2e 断言）

1. `PITR_INFO` 的 `snapshot_index ≤ target_index ≤ last_wal_index`；
2. 恢复节点选主（`raftctl --leader` 或 `/readyz` 200）；
3. SQL 查询：`target_index` 之前的 key 存在且值正确（如 `k40=v40`）；
4. `target_index` 之后的写**不可见**（如 `k43` 不存在 / 或 `k0` 仍是目标时间点之前的旧值）；
5. `/metrics` 的 `raft_last_applied == last_wal_index`（WAL 边界即最后记录）；
6. 目标时间模式：断言 `PITR_INFO.target_index` = 时间线安全边界，且该边界之后的 key 不可见、边界之前的可见。

### 7.6 失败模式与退出码

| 退出码 | 含义 | 触发 |
|---|---|---|
| 0 | 成功 | 输出目录就绪 |
| 2 | 用法/CLI/输出目录问题 | 缺参数、target-index 与 target-time 同时给、OUT 非空且无 `--force` |
| 3 | 无可用恢复点 | 无快照且 WAL 不覆盖、target-time 早于任何归档事件、`--node` 不存在 |
| 4 | 完整性失败 | 对象 size/CRC 不符、MANIFEST 不合法、WAL 段头/记录 CRC 坏、归档缺口 |
| 5 | 目标超出归档水位 | `--target-index > last archived index`（index 模式） |
| 6 | 对象存储 I/O 失败 | URI 不可读/权限/磁盘满 |
| 7 | 输出写入失败 | OUT 不可写、rename 失败 |

### 7.7 与现有 `pitr_restore.sh` / `pitr_truncate_wal.py` 的关系

- **`bustub-pitr` 是唯一 C++ 实现**：选择、下载、截断、校验、组装、`PITR_INFO`。
- `pitr_restore.sh` 保留为**兼容包装**：无 `--object-store-uri` 走旧本地逻辑（同时修 `pitr_truncate_wal.py` 的 magic）；有 `--object-store-uri` 则 `exec bustub-pitr restore ...`（参数映射），两种模式都写 `PITR_INFO`（`restore_mode=object-store` / `local`）。
- **`pitr_truncate_wal.py` 修 2 处**（S6）：`:44` 段头 magic 改为 `WLS1`（与 `wal_log.cpp:32` 一致），并补段头 CRC 校验（offset 16）+ 记录 CRC 校验；用"真实 WalLog 段"做 golden（e2e 模式 A）。
- **一致性测试**：`wal_archive_test` 用 `WalLog` 真写一段 → `wal_archive::ScanSegmentFile` 解析 → 字段逐项相等；python 修完后由 `verify_pitr.sh` 模式 A 覆盖（C++ 与 python 输出 CURRENT 都交给 `WalLog::Open` 接受）。
- `sync_archive_object_store.sh` **不修改**，文档标注"被 `SnapshotArchiver` + `bustub-pitr upload` 取代（deprecated，Phase 7 可删）"。

---

## 8. 文件清单（新增 / 修改 / 不动）

### 8.1 新增（源码/头 15 个）

| # | 文件 | 预算行数 | 职责 | 步骤 |
|---|---|---|---|---|
| 1 | `src/include/replication/object_store.h` | ~150 | Port + `ObjectInfo`/`ObjectStoreUri`/`ObjectFileInfo` + 工厂声明 + not-found 前缀 | S1 |
| 2 | `src/replication/object_store.cpp` | ~170 | URI 解析、key 校验、`MakeObjectStore`、`UnsupportedObjectStore`（s3 stub） | S1 |
| 3 | `src/include/replication/local_object_store.h` | ~70 | `LocalObjectStore` 声明 | S1 |
| 4 | `src/replication/local_object_store.cpp` | ~380 | 路径映射/安全、原子写/发布、流式上传下载、List/Exists/Delete、Windows 重试 | S1 |
| 5 | `src/include/replication/snapshot_backend.h` | ~110 | `SnapshotBackend` Port（接口） | S2 |
| 6 | `src/include/replication/local_snapshot_backend.h` | ~60 | 本地适配器声明 | S2 |
| 7 | `src/replication/local_snapshot_backend.cpp` | ~140 | 逐方法转发 `SnapshotStore` | S2 |
| 8 | `src/include/replication/object_store_snapshot_backend.h` | ~150 | 组合后端 + 上传/下载/时间线声明 + `PitrTimelineEntry` | S3 |
| 9 | `src/replication/object_store_snapshot_backend.cpp` | ~430 | `UploadLatest/UploadGeneration/Download*/RemoteSnapshotIndexes/AppendTimeline/ReadTimeline` | S3 |
| 10 | `src/include/replication/snapshot_archiver.h` | ~110 | Archiver 声明 + options/stats | S4 |
| 11 | `src/replication/snapshot_archiver.cpp` | ~300 | 线程循环、快照/WAL 上传、退避、journal、Stats | S4/S5 |
| 12 | `src/include/replication/wal_archive.h` | ~110 | 段信息/扫描/按索引截断/CURRENT 写入（复用 `wal_record.h` 记录解析） | S5 |
| 13 | `src/replication/wal_archive.cpp` | ~320 | 段头 CRC/记录 CRC 严格校验、`TruncateTo`、`WriteCurrent` | S5 |
| 14 | `src/include/replication/pitr_planner.h` | ~90 | 纯算法：目标索引/时间解析、快照与段选择、计划结构（可离线单测） | S6 |
| 15 | `src/replication/pitr_planner.cpp` | ~180 | 选择算法（无 I/O，输入 timeline/远端索引/段列表） | S6 |

**新工具（4 个）**：`tools/bustub-pitr/{CMakeLists.txt,main.cpp,options.h,options.cpp}`（main 只做 parse → list/upload/restore；逻辑在 `pitr_planner` + backend + `wal_archive`）。
**新测试（6 个）**：`test/replica/object_store_test.cpp`、`snapshot_backend_test.cpp`、`object_store_snapshot_backend_test.cpp`、`snapshot_archiver_test.cpp`、`wal_archive_test.cpp`、`pitr_planner_test.cpp`（可再加 `test/replica/test_object_store_helpers.h` 非 target 辅助头）。
**新脚本（2 个）**：`scripts/linux/verify_pitr.sh`（POSIX e2e，CI full 阶段）、`scripts/phase6/verify_phase6.py`（静态门禁）。

### 8.2 修改（17 个文件 = 表内 16 行，其中第 16 行含 2 个既有测试；源码/构建/工具 12 + 脚本 3 + 既有测试 2）

| # | 文件 | 改动点 | 为什么 | 步骤 |
|---|---|---|---|---|
| 1 | `src/include/replication/config.h` | 追加 4 字段（27→31）+ 注释 | 配置源唯一 | S4 |
| 2 | `src/replication/config.cpp` | 4 个 key 解析（`object_store_prefix/sync_interval_ms/timeout_ms/verify`） | `replicationd --config` 可读 | S4 |
| 3 | `src/replication/startup.cpp` | `object_store_uri` 校验重写（§6.2）+ 3 条新 warning | 禁止静默忽略 | S4 |
| 4 | `src/include/bustub_replica/replica_builder.h` | `ReplicaBuildFailure` 追加 `kObjectStore` / `kSnapshotBackend`；注释 | 失败可分类 | S4 |
| 5 | `src/bustub_replica/replica_builder.cpp` | `BuildOwnedRuntime` B4 之后创建 `ObjectStore`/`ObjectStoreSnapshotBackend`/`SnapshotArchiver`（URI 非空时）；B10 移交；注册 5 个指标 | 接线 | S4/S5 |
| 6 | `src/include/bustub_replica/replica_app.h` | `ReplicaOwnedRuntime` 尾部追加 `object_store` / `snapshot_backend` / `archiver`（声明顺序 = 析构契约） | 所有权 | S4 |
| 7 | `src/bustub_replica/replica_app.cpp` | Start 增 S4.5 `archiver.Start`；`Stop`/`RollbackStart` 增 `archiver.Stop()`（最先） | 生命周期 | S4 |
| 8 | `tools/bustub-replica/options.h` | 4 个 Options 字段 | CLI | S4 |
| 9 | `tools/bustub-replica/options.cpp` | 4 个 flag 解析 + `MakeReplicaConfig` 赋值 + `PrintUsage` 4 行 | CLI | S4 |
| 10 | `src/replication/CMakeLists.txt` | +7 个新 `.cpp`（object_store/local_object_store/local_snapshot_backend/object_store_snapshot_backend/snapshot_archiver/wal_archive/pitr_planner） | 构建 | S1–S6 |
| 11 | `tools/CMakeLists.txt` | `add_subdirectory(bustub-pitr)` 一行 | 新工具 | S6 |
| 12 | `scripts/linux/ci.sh` | `TARGETS` 46 → 52；新增 `p6 static gate` 阶段；full 新增 `object store + PITR e2e` 阶段 | 门禁/回归 | S0/S6 |
| 13 | `scripts/linux/pitr_restore.sh` | 可选 `--object-store-uri` 转调 `bustub-pitr`；默认本地模式不变 | 兼容 + 新路径 | S6 |
| 14 | `scripts/linux/pitr_truncate_wal.py` | 段头 magic `WALR` → `WLS1`；补段头/记录 CRC 校验 | 修 P0 缺陷（§0 发现 1） | S6 |
| 15 | `tools/replicationd/replicationd.cpp` | 显式拒绝非空 `object_store_uri`（+2 行） | 防静默忽略（P6-U7 例外，需 D4） | S4 |
| 16 | `test/replica/replica_config_test.cpp` / `test/recovery/startup_test.cpp` | 扩写：URI 合法/非法/s3、4 新字段、warning | 配置门禁 | S4 |

> `tools/bustub-replica/main.cpp` **0 行改动**（仍 76 行）；根 `CMakeLists.txt` / `test/CMakeLists.txt` **0 行改动**；`src/bustub_replica/CMakeLists.txt` 若 Archiver 放 `src/replication/` 则 **0 行改动**。

### 8.3 不动清单（Phase 6 硬冻结，逐哈希/逐声明复核）

| 项 | 文件/对象 | 复核 |
|---|---|---|
| disk 25 文件 | `artifacts/ci/p5_s1_baseline/disk_format.sha256` 的 25 条（WAL/`SnapshotStore`/`SnapshotFile`/`HardState`/`SqlCommand`/`SqlStateMachine` 等） | P6 门禁逐 sha256 比对；**全部不变**（Plan A） |
| 61 API | `src/include/replication/tcp_transport.h` 公有段（65 条/61 兼容 API） | P6 门禁与 Phase 5 `public_api_61` 逐字 diff |
| wire | `tcp_transport.cpp` 的 `kMagic=0x314C5242`、39 个编解码函数；`raft_messages.h`/`client_messages.h` | P6 门禁文本断言 + 哈希 |
| Phase 5 Builder 契约 | `ReplicaBuilder` 公有方法、one-shot、B0–B10 顺序、错误分类旧值、`Validate()` 行为 | P6 门禁 + `replica_builder_test` 回归 |
| `main.cpp` | 76 行、parse→Build→Start→Run | `wc -l` + 哈希 |
| 旧测试语义 | 46 个既有测试文件（仅 2 个扩写 + 6 个新增） | diff 白名单 |
| 脚本行为 | `verify_p4.sh`/`verify_p5.sh`/`verify_backup.sh`/`rebuild_sql_replica.sh`/`sync_archive_object_store.sh` | CI/手工回归；不改 |

### 8.4 CMake / CI / 文档变更

- **CMake**：`src/replication/CMakeLists.txt`（+7 个新 `.cpp`）、`tools/CMakeLists.txt`（+1 行）、`tools/bustub-pitr/CMakeLists.txt`（新）。**根与 test CMake 不变**；测试 target 由 `test/CMakeLists.txt:5` 的 `GLOB_RECURSE` 自动发现，新增测试后**必须 reconfigure**（Windows 同样）。
- **CI**：`TARGETS` 46 → 52；full 阶段 +2（`p6 static gate` 便宜；`object store + PITR e2e` 只在 `QUICK=0`）；预计 full 14 → 16 阶段（quick 7 → 8），耗时预计 +40–70 s（现状 1025 s，登记为已知超预算）。
- **文档**：本文（新增，计划）；Phase 6 完成后 `28_Phase6完成报告.md` + `00_总纲`/`11` 回填（§12）。`scripts/phase5/verify_phase5.py` **退役为历史证据**（不再进 CI；其 A/B/C 断言由 P6 门禁继承）。
- **证据目录**：`artifacts/ci/p6_s0_baseline/`（冻结基线 + P6 门禁首跑）、`artifacts/ci/p6_s7/`（全量验证 SUMMARY）、`artifacts/ci/p6_e2e/`（PITR e2e 日志/对象存储现场）、`artifacts/rollback/p6_sN_<date>/`（每步文件快照 + SHA256SUMS + MANIFEST）。

---

## 9. 测试清单

### 9.1 单元测试（6 个新 target；跨平台）

| 文件 | 用例数（估） | 覆盖点 |
|---|---|---|
| `test/replica/object_store_test.cpp` | ~24 | URI 解析（8 例：file 绝对/Windows 盘符/空/相对/双斜杠/query/`..`/s3）；key 拒绝分支（10）；Put/Get 二进制往返；覆盖写；`PutFile/GetFile` 2 MiB 多块 + size/CRC；`Exists` 成功+真假；`List` 前缀/排序/嵌套/空；`Delete` 幂等；not-found vs 错误；symlink 逃逸；`MakeObjectStore("s3://")` unsupported |
| `test/replica/snapshot_backend_test.cpp` | ~14 | `LocalSnapshotBackend` 与 `SnapshotStore` 逐方法对拍（Save/Load/SaveFromFile/LatestStatePath/LatestIndex/GenerationCount/SizeBytes/Directory/CleanupBroken）；`nullptr store` 防御；`Kind` |
| `test/replica/object_store_snapshot_backend_test.cpp` | ~18 | 上传后远端布局/键名；`ARCHIVE_META` 字段；幂等（重复上传不重传，用 fake store 计数）；下载往返（index/term/state 逐字节相等）；MANIFEST 坏/CRC 坏/尺寸坏 → 拒绝 + `.corrupt`；`RemoteSnapshotIndexes` 排序；时间线追加/读取；两代上传后 timeline 两条 |
| `test/replica/wal_archive_test.cpp` | ~14 | 用真实 `WalLog` 写段 → `ScanSegmentFile` 字段相等（**交叉测试**）；段头 CRC 坏/记录 CRC 坏/半截段拒绝；`TruncateTo` 精确截断（含末段重写）；`CURRENT` 被 `WalLog::Open` 接受；target < 首段 / target > 末记录 的错误 |
| `test/replica/snapshot_archiver_test.cpp` | ~12 | `TickOnce` 上传新快照；同代第二次 tick 无操作；WAL 段上传；半截段跳过重试；对象存储失败（fake store 注入）→ 计数不崩；`Stop()` join（超时保护）；`interval_ms=0` 不启动线程；Stats 正确 |
| `test/replica/pitr_planner_test.cpp` | ~14 | index 目标选快照（有/无 ≤ target）；time 目标解析（段边界、无归档、T 晚于水位 clamped）；gap 检测；`target < 最小快照` 的空快照规则；`target > 水位`；计划结构输出 |

合计约 **96 个用例**（文件级 IO 为主，单次 < 1 s；预计 6 target 总时长 < 10 s）。

### 9.2 端到端 / 脚本测试

| 测试 | 内容 | 何时跑 |
|---|---|---|
| `scripts/linux/verify_pitr.sh`（新） | 3 节点 SQL 集群（`bustub-replica --serve` + `--object-store-uri file://$WORK/objectstore` + `--archive-dir`）→ CREATE/INSERT k0..k42 → `raftctl --snapshot` → 再写 k43..k47 → 等 Archiver 上传（轮询对象目录超时）→ SIGTERM 停集群 → `bustub-pitr restore --target-index 42` → 启动恢复节点（`/readyz` 200、选主）→ SELECT 断言 k0..k42 可见、k43.. 不可见 → `PITR_INFO` 字段校验 → 再跑 `--target-time` 变体（时间线边界）→ 失败注入（删一个 state.bin 副本 → exit 4；空 store → exit 3）→ 模式 A（本地 `pitr_restore.sh` + 修好的 python） | CI full 新阶段 |
| `verify_backup.sh`（既有） | 在线快照备份 + 恢复点语义 | CI `online backup`（回归） |
| `verify_phase5.sh`（既有） | 3 节点 SQL e2e | 手工/回归 |
| `verify_p4.sh` / `verify_p5.sh`（既有） | 部署演练/soak | CI full（回归） |
| `bustub-pitr list/upload` 冒烟 | 对 file:// 本地 store 的 list/upload/restore 全流程（脚本内） | e2e 内 |

### 9.3 S3 skip 策略（"S3 仅可选"的测试口径）

1. **默认构建**：`MakeObjectStore("s3://bucket/x")` → nullptr + error 含 `"s3 object store is not available in this build"`；`ValidateConfig` 对 s3 URI → error。单测固定断言，**不发起任何网络**。
2. `object_store_test` 里 `S3IsExplicitlyUnsupported` 用例**永远运行**（不是 gtest skip）——因为"明确不支持"是交付物；不写 `GTEST_SKIP` 假装绿。
3. 将来 `BUSTUB_OBJECT_STORE_S3=ON` 时：新增 `test/replica/s3_object_store_test.cpp`，用 `#if !defined(BUSTUB_WITH_S3)` 跳过 + 必须有凭据才跑；Phase 6 不提供该 target（文档写清"可选路径的测试契约"）。
4. CI 永不访问外网/对象存储服务；e2e 只用 `file://`。

### 9.4 sanitizer / Windows / Valgrind / 覆盖率

- **6 个新 target 进 `TARGETS`** → base/ASan/TSan/UBSan 四构建全跑（CI 既有机制）。
- **TSan 重点**：Archiver 线程 vs `SnapshotStore::LatestIndex`（`latch_` 保护）/ Stop 竞争；单测用 `WaitUntil` 避免墙钟断言（沿用 Phase 5 口径）。
- **Windows**：reconfigure（GLOB）+ 6 个新测试；`local_object_store` 的 `MoveFileExW` 替换路径与 `file:///C:/...` URI 必须有专测；PITR e2e POSIX-only（诚实登记到 D9/不能声称）。
- **Valgrind**：至少跑 `object_store_test` + `snapshot_archiver_test`（线程/资源泄漏敏感）。
- **覆盖率**：`src/replication` 行覆盖率不低于 83.7%（新代码以 temp-dir 测试为主，容易覆盖）；新增文件纳入 coverage 报告（`ci.sh` 的 `lcov --extract src/replication/*` 自动包含）。
- **门禁脚本**：`python3 scripts/phase6/verify_phase6.py .` 纳入 CI（新阶段），覆盖 §0.1 的静态判据（61 API/wire/disk 25 哈希/配置字段/新文件/CMake 白名单/TARGETS/变更集/Layer/文档）。

### 9.5 测试数据与隔离（防 flake）

- 所有本地文件测试用 `std::filesystem::temp_directory_path()/bustub_p6_<name>_<pid>`（沿用 `file_util_test.cpp:31-35` 模式），测试开始 `remove_all`、结束清理。
- e2e 端口用 `verify_phase5.sh` 同款"探测空闲端口 + 固定段基底"策略；每个节点独立 `WORK` 子目录；所有等待用 `WaitUntil(deadline)`，不用裸 `sleep` 断言。
- e2e 写行数 ≤ 64、state ≤ 4 MiB，避免 CI 时长与磁盘压力（现状 CI 已 1025 s 超预算）。
- 对象存储现场与日志落 `artifacts/ci/p6_e2e/`（失败时保留，便于定位）。

### 9.6 `ci.sh` 变更明细

- `TARGETS`：46 + 6 = **52**（新增 6 行，顺序追加在尾部，保留既有 46 的顺序）。
- 新阶段 1：`step "p6 static gate"` → `python3 scripts/phase6/verify_phase6.py .`（quick/full 都跑，<1 s）。
- 新阶段 2（full only）：`step "object store + PITR e2e"` → `bash scripts/linux/verify_pitr.sh`（`BUILD_DIR`/`WORK_DIR` 可配）。
- 预计阶段数：quick 7 → 8；full 14 → 16。完成报告必须给出实测耗时（不写"预计"）。

---

## 10. 分步执行顺序（S0–S7，8 步；每步写范围 / 验收 / 回滚）

> 纪律：每步一个可独立编译/测试/回滚的单元；**不修改 §8.3 不动清单**；每步结束写
> `artifacts/rollback/p6_sN_<date>/{before,files}` + `SHA256SUMS`（仓库无 git，回滚靠文件快照，与 Phase 4/5 同口径）。
> 依赖关系：S0 → S1 → S2 → S3 → S4 → S5 → S6 → S7 **串行**（接口/接线下游依赖上游）；唯一可并行的是 S2 的测试编写与 S4 的配置文档草拟（两个人时）。

### 10.1 总表

| 步 | 目标 | 主要写范围 | 验收命令 | 回滚点 | 估时 |
|---|---|---|---|---|---|
| S0 | Phase 5 基线冻结 + P6 门禁骨架 + CI 接线 | `scripts/phase6/verify_phase6.py`（新）、`artifacts/ci/p6_s0_baseline/**`、`artifacts/rollback/p6_s0_20261128/**`、`scripts/linux/ci.sh`（阶段接入） | `python3 scripts/phase6/verify_phase6.py .` PASS（对 Phase 5 终态）；`bash scripts/linux/ci.sh --quick` PASS | 无源码改动；删新 artifacts/脚本即回 Phase 5 树 | 0.5 人日 |
| S1 | ObjectStore Port + URI + LocalObjectStore + 工厂/unsupported + 单测 | `object_store.{h,cpp}`、`local_object_store.{h,cpp}`、`test/replica/object_store_test.cpp`、`src/replication/CMakeLists.txt`、`ci.sh`（+1 target） | `object_store_test` 全绿 ×3；`ci.sh --quick` PASS；P6 门禁（新文件/分层）PASS；disk 25 哈希不变 | `p6_s1_before`（CMake/ci.sh + 新文件不存在） | 1.5 人日 |
| S2 | `SnapshotBackend` + `LocalSnapshotBackend` + 对拍测试 | `snapshot_backend.h`、`local_snapshot_backend.{h,cpp}`、`test/replica/snapshot_backend_test.cpp`、CMake、`ci.sh`（+1） | `snapshot_backend_test` 全绿；与 `SnapshotStore` 行为逐项一致；`chunked_snapshot_test`/`snapshot_state_test` 回归绿 | `p6_s2_before` | 1.0 人日 |
| S3 | `ObjectStoreSnapshotBackend`（上传/下载/清单/时间线）+ 测试 | `object_store_snapshot_backend.{h,cpp}`、`test/replica/object_store_snapshot_backend_test.cpp`、CMake、`ci.sh`（+1） | 上传→下载往返逐字节；幂等；损坏检测；时间线追加/读取 | `p6_s3_before` | 1.5 人日 |
| S4 | 配置 4 字段 + 校验 + CLI + Builder/App 接线（仅快照上传） | `config.h`/`config.cpp`/`startup.cpp`、`replica_builder.{h,cpp}`、`replica_app.{h,cpp}`、`options.{h,cpp}`、`replicationd.cpp`（D4）、2 个测试扩写、`archiver.{h,cpp}`（S4 先上快照部分） | `--check-config` 合法 0/非法 2/s3 2；`replica_config_test`+`startup_test` 全绿；`file://` 启动后 `raftctl --snapshot` → 对象存储出现 `snap-N`；`Stop` 干净（TSan 0）；`verify_backup/p4/p5` 回归 PASS | `p6_s4_before`（S4 涉及的全部修改文件 + CMake/ci.sh 快照） | 1.5 人日 |
| S5 | WAL 归档上传：`wal_archive` + Archiver WAL 部分 + 时间线 | `wal_archive.{h,cpp}`、`snapshot_archiver.cpp`（WAL 分支）、`test/replica/wal_archive_test.cpp`、`ci.sh`（+1） | 真实 `WalLog` 段交叉解析一致；`archive_dir` 出现新段后上传 + `.META` + timeline；半截段拒绝；journal 幂等 | `p6_s5_before` | 1.0 人日 |
| S6 | `bustub-pitr` + `pitr_planner` + 脚本修复 + e2e + CI 阶段 | `tools/bustub-pitr/**`、`pitr_planner.{h,cpp}`、`scripts/linux/verify_pitr.sh`、`scripts/linux/pitr_restore.sh`、`scripts/linux/pitr_truncate_wal.py`、`ci.sh`（+2 target + 2 阶段） | `pitr_planner_test` 全绿；`verify_pitr.sh` PASS（index + time + 失败注入 + 本地模式 A）；`pitr_truncate_wal.py` 修后本地 PITR PASS | `p6_s6_before` | 1.5–2.0 人日 |
| S7 | 全量验证 + P6 门禁终版 + 文档回填 + 证据归档 | `docs/整合/28_Phase6完成报告.md`（新）、`docs/整合/00_总纲.md`、`11`（回填）、`artifacts/ci/p6_s7/**`、`artifacts/ci/p6_e2e/**` | §0.1 P6-D1–D10 全过；`ci.sh` full 16/16；sanitizer 0；Windows 重建；`lint_docs.py` PASS；最终树哈希落盘 | 代码回滚点 = S6 完成树 | 1.0 人日 |

合计 **约 9.5–10 人日**（不含 lead 决策等待与 Windows 机器排队）。

### 10.2 S0：基线冻结 + P6 门禁骨架

| 项 | 内容 |
|---|---|
| 目标 | 冻结 Phase 5 终态哈希（61 API/wire/disk 25/配置字段/Builder 公有段/main 76/46 target）；建 P6 门禁；CI 接入 |
| 写范围 | 新增 `scripts/phase6/verify_phase6.py`、`artifacts/ci/p6_s0_baseline/**`、`artifacts/rollback/p6_s0_20261128/**`；修改 `scripts/linux/ci.sh`（加 p6 gate 阶段，先不改 TARGETS） |
| 动作 | ① 复用 `scripts/phase5/verify_phase5.py` 的 A/B/C 断言实现（逐字复制方法，允许复制脚本片段）；② 冻结 31 字段前的 27 字段期望、Phase 5 `public_api_61`、`disk_format.sha256`、`cmake.sha256`、`cli_flags_15.txt`；③ P6 门禁先以"Phase 5 终态 = 全 PASS"为基线；④ `ci.sh` 阶段 `p6 static gate` |
| 验收 | `python3 scripts/phase6/verify_phase6.py .` → 全 PASS；`bash scripts/linux/ci.sh --quick` PASS（8 阶段）；`artifacts/ci/p6_s0_baseline/after.sha256` 生成 |
| 回滚 | 不涉及源码：删新增脚本/artifacts + ci.sh 回退即回 Phase 5 树 |
| 依赖 | 无（Phase 5 已完成） |

### 10.3 S1：ObjectStore Port + LocalObjectStore

| 项 | 内容 |
|---|---|
| 目标 | §3/§4 落地；`file://` 本地对象存储可用；s3 明确 unsupported；单测闭环 |
| 写范围 | 新增 `object_store.h`/`object_store.cpp`/`local_object_store.h`/`local_object_store.cpp`/`test/replica/object_store_test.cpp`；修改 `src/replication/CMakeLists.txt`、`ci.sh`（+1 target）、P6 门禁期望（新文件/接口断言） |
| 动作 | URI 解析/key 校验/工厂/Unsupported；原子写/流式/校验/List/Exists/Delete；临时目录隔离；Windows `MoveFileExW` 分支 |
| 验收 | `object_store_test` ×3 轮全绿；`ci.sh --quick` PASS；Windows 编译该测试通过；`disk 25` / 61 API 哈希不变 |
| 回滚 | `artifacts/rollback/p6_s1_20261128/`（CMake/ci.sh before；新文件删除） |
| 依赖 | S0 |

### 10.4 S2：SnapshotBackend + LocalSnapshotBackend

| 项 | 内容 |
|---|---|
| 目标 | §5.1/§5.2；`LocalSnapshotBackend` 与 `SnapshotStore` 行为等价（对拍） |
| 写范围 | 新增 `snapshot_backend.h`/`local_snapshot_backend.{h,cpp}`/`test/replica/snapshot_backend_test.cpp`；修改 CMake、`ci.sh`（+1） |
| 动作 | Port 接口；直转发；`nullptr` 防御；对拍测试（Save/Load/SaveFromFile/LatestStatePath/GenerationCount/SizeBytes/Directory/CleanupBroken） |
| 验收 | 新测试全绿；既有 snapshot 相关 target（`chunked_snapshot_test` / `snapshot_state_test` / `snapshot_test`）回归绿；`snapshot_store.*` 哈希不变 |
| 回滚 | `p6_s2_before`（CMake/ci + 新文件） |
| 依赖 | S1 |

### 10.5 S3：ObjectStoreSnapshotBackend

| 项 | 内容 |
|---|---|
| 目标 | §5.3/§5.6：上传一代/下载一代/远端索引/时间线/归档清单；幂等与损坏检测 |
| 写范围 | 新增 `object_store_snapshot_backend.{h,cpp}`、`test/replica/object_store_snapshot_backend_test.cpp`；改 CMake、`ci.sh`（+1） |
| 动作 | 上传步骤 1–7、下载步骤 1–6、`ARCHIVE_META`/`PITR_TIMELINE` 格式、`.corrupt` 隔离、幂等跳过 |
| 验收 | 往返逐字节一致；重复上传不重传（fake store 计数）；坏 MANIFEST/CRC/尺寸 → 拒绝；时间线两条；`LocalSnapshotBackend` 行为不变 |
| 回滚 | `p6_s3_before` |
| 依赖 | S2 |

### 10.6 S4：配置 + CLI + Builder/App 接线（仅快照上传）

| 项 | 内容 |
|---|---|
| 目标 | §6 配置/校验/凭据；Archiver 接入 `ReplicaOwnedRuntime`；`file://` 节点能自动上传快照；`--check-config` 行为正确 |
| 写范围 | §8.2 的 1/2/3/4/5/6/7/8/9/15/16 + `snapshot_archiver.{h,cpp}`（先快照部分）+ CMake；`main.cpp` 不动 |
| 动作 | 4 字段；URI 校验（file 可写探测/s3 fail-fast）；Builder 创建 ObjectStore+Backend+Archiver；App Start S4.5/Stop 最先/回滚；5 指标注册；options 4 flag；replicationd 显式拒绝（D4） |
| 验收 | ① `--check-config`：好配置 0、坏 URI 2、s3 2；② 旧 golden 9 组逐行不变；③ `replica_config_test`/`startup_test`/`replica_builder_test`/`replica_app_test` 全绿；④ 3 节点 `--object-store-uri file://` 起服 → `raftctl --snapshot` → 对象存储出现 `node-<id>/snapshots/snap-N/{MANIFEST,state.bin,ARCHIVE_META}`；⑤ Stop 后无残留线程（TSan/看门狗）；⑥ `verify_backup/p4/p5` 回归 PASS |
| 回滚 | `p6_s4_before`（S4 涉及的全部修改文件 + CMake/ci.sh 快照） |
| 依赖 | S3 |

### 10.7 S5：WAL 归档上传

| 项 | 内容 |
|---|---|
| 目标 | §2.4/§5.5：`wal_archive` 读取/校验；Archiver 上传已归档段 + `.META` + timeline + journal |
| 写范围 | 新增 `wal_archive.{h,cpp}`、`test/replica/wal_archive_test.cpp`；改 `snapshot_archiver.cpp`（WAL 分支）、CMake、`ci.sh`（+1） |
| 动作 | 段头 CRC + 记录 CRC 严格校验；`TruncateTo`/`WriteCurrent`；Archiver 扫描/跳过半截/幂等/journal |
| 验收 | 交叉测试（真实 `WalLog` 段）；`raftctl --snapshot` 后 `archive_dir` 新段被上传 + `.META` + timeline 出现 wal 行；半截段不被上传且下轮重试；`WalLog` 对输出 `CURRENT`/段文件可正常 `Open`/`Recover` |
| 回滚 | `p6_s5_before` |
| 依赖 | S4 |

### 10.8 S6：`bustub-pitr` + 脚本修复 + e2e

| 项 | 内容 |
|---|---|
| 目标 | §7 全流程；`bustub-pitr list/upload/restore`；`pitr_planner`；修 `pitr_truncate_wal.py`；`verify_pitr.sh`；CI 阶段 |
| 写范围 | 新增 `tools/bustub-pitr/**`、`src/include/replication/pitr_planner.h`、`src/replication/pitr_planner.cpp`、`test/replica/pitr_planner_test.cpp`、`scripts/linux/verify_pitr.sh`；修改 `tools/CMakeLists.txt`、`scripts/linux/pitr_restore.sh`、`scripts/linux/pitr_truncate_wal.py`、`src/replication/CMakeLists.txt`、`ci.sh`（+2 target +2 阶段） |
| 动作 | 选择算法（index/time/gap/空快照/clamped）；下载物化；截断；`PITR_INFO`/`restore.meta`；退出码；python 修 magic + CRC；e2e 两种模式 + 失败注入 |
| 验收 | `pitr_planner_test` 全绿；`verify_pitr.sh` PASS（index/time/失败注入/本地模式 A）；`pitr_restore.sh` 老用法（本地）不回退；`verify_backup.sh` 回归 PASS |
| 回滚 | `p6_s6_before` |
| 依赖 | S5 |

### 10.9 S7：全量验证 + 文档

| 项 | 内容 |
|---|---|
| 目标 | §0.1 P6-D1–D10 全过；完成报告 + 文档回填 + 最终证据 |
| 写范围 | 新增 `docs/整合/28_Phase6完成报告.md`、`artifacts/ci/p6_s7/**`、`artifacts/ci/p6_e2e/**`；修改 `docs/整合/00_总纲.md`、`docs/整合/11_Phase1-6检查与剩余问题.md` |
| 动作 | Linux 全量 CI（16 阶段/52 target）；ASan/TSan/UBSan/Valgrind；coverage；Windows reconfigure + 6 新测试；PITR e2e 归档；P6 门禁终版；`/metrics` 名称集（60 → 65）证据；最终树哈希 |
| 验收 | P6-D1–D10 全过；`lint_docs.py` PASS；`artifacts/ci/p6_s7/SUMMARY.md`；回滚链完整 |
| 回滚 | 代码回滚点 = S6 完成树；S7 只改文档/证据 |
| 依赖 | S1–S6 全部 |

### 10.10 并行/串行判定

| 关系 | 判定 |
|---|---|
| S1 → S2 → S3 | **串行**（S3 依赖 S2 接口；S2 依赖 S1 的类型） |
| S4 | 依赖 S3（Archiver 用 `ObjectStoreSnapshotBackend` 类型）；配置部分可与 S3 并行草拟，但合入串行 |
| S5 → S6 | **串行**（S6 的下载/截断依赖 `wal_archive` 与上传布局） |
| S7 | 必须最后 |
| 两人并行建议 | 甲：S1→S2→S3；乙：S6 工具骨架（CLI/`pitr_planner` 纯算法 + 假后端）可在 S3 完成后先写测试；S4 的 `startup_test` 用例可提前草拟（文件不冲突） |
| 与 Phase 5 证据 | 不冲突：`artifacts/ci/p5_*` 只读，不清理、不重写（R-ROLL-01 口径） |

---

## 11. 风险与不改变项

### 11.1 不改变项（Phase 6 的硬承诺，P6-U1–U10）

| # | 对象 | 承诺 | 复核方式 |
|---|---|---|---|
| U1 | wire | `tcp_transport.cpp` 的 `kMagic=0x314C5242`、39 个 `Encode*/Decode*`/`FillAppendEntries` 不重写；`raft_messages.h`/`client_messages.h` 逐字节不变 | P6 门禁 A/B 断言 + 哈希；`replication_protocol_test`/`tcp_robustness_test` 回归 |
| U2 | disk | Phase 5 的 **disk 25 文件逐字节不变**：WAL 段头/记录（`WLS1`/`WALR`）、`SnapshotStore` MANIFEST v2、`SnapshotFile` v1（`SNP1`）、`HardState`、`SqlCommand` v2/v3、`SQP5` | `disk_format.sha256` 25/25 哈希；durability/crash_matrix/snapshot 系列回归 |
| U3 | 61 API | `ReplicaServer` 65 条公有声明 / 61 兼容 API 逐字不变（不新增、不删、不改签名） | `public_api_61`（Phase 5 冻结）逐字 diff |
| U4 | Phase 5 Builder | `ReplicaBuilder` 公有 API/one-shot/B0–B10 顺序/旧错误分类语义/`Validate()` 不变；仅追加 2 枚举值 + 可选装配分支 | `replica_builder_test` 17 例回归 + P6 门禁文本断言 |
| U5 | 既有测试 | 46 个既有测试文件用例语义不变（仅 `replica_config_test`/`startup_test` 扩写 + 6 个新增文件） | diff 白名单 + 全量 CI |
| U6 | CMake/构建 | 根 `CMakeLists.txt`、`test/CMakeLists.txt`、构建类型/选项不变；仅 `src/replication/CMakeLists.txt`（+源文件）、`tools/CMakeLists.txt`（+1 行）、新工具 CMake | 哈希 + P6 门禁 CMake 白名单 |
| U7 | `replicationd` | CLI/配置 key/`--check-config`/启动停机行为不变；**唯一例外**：非空 `object_store_uri` 显式拒绝（exit 2，防静默忽略；D4 决策） | `verify_p4.sh`/`verify_p5.sh`/`startup_test` |
| U8 | CLI/main | `main.cpp` 76 行且逐字节不变；15 个旧 flag 语义逐字不变；新增 4 flag 只往 `options.{h,cpp}` 加 | `wc -l` + 哈希 + golden |
| U9 | 既有脚本 | `verify_p4.sh`/`verify_p5.sh`/`verify_backup.sh`/`rebuild_sql_replica.sh`/`sync_archive_object_store.sh` 不改（`pitr_restore.sh`/`pitr_truncate_wal.py` 只做兼容修复，见 §8.2） | CI/手工回归 + diff |
| U10 | 证据/回滚 | Phase 5 的 `artifacts/ci/p5_*`、`artifacts/rollback/p5_*` 只读、不删；`build/` 与 sanitizer 构建目录保留 | S7 收尾 `after.sha256` + 清单检查 |

### 11.2 风险表

| ID | 级别 | 风险 | 影响 | 缓解/验收 |
|---|---|---|---|---|
| P6-R01 | **P0** | 上传 I/O 干扰 Raft/apply（锁内做 IO、线程饥饿） | 提交延迟/超时/选主抖动 | Archiver 独立线程、不持 Raft 锁；失败退避；`verify_p5.sh` soak + TSan；上传只在快照发布后读不可变代 |
| P6-R02 | **P0** | 本地快照代被 GC 后才上传 → 归档缺口 | PITR 少快照/失败 | 默认 tick 1000 ms << 快照间隔；检测到新代立即传；对象存储模式下 `SetKeepGenerations(3)`；`ARCHIVE_META` 记录缺口；PITR gap 检测 exit 4 |
| P6-R03 | P1 | 归档 WAL 段是"复制中"的半截文件 → 上传坏段 | PITR 校验失败 | 上传前 `wal_archive` 严格校验（段头 CRC + 记录 CRC + 尾完整）；坏段跳过下轮重试；不删本地 |
| P6-R04 | P1 | 对象存储不可用导致启动/停机卡住 | 可用性 | Start 不探测网络（URI 只做语法/本地可写）；运行期失败只计数；`Stop()` 条件变量唤醒 + 有界 join；单测注入故障 |
| P6-R05 | **P0** | PITR 恢复到目标时间之后（越界） | 数据错误 | 时间目标只取"已完整归档段"的 `last_index`（段级安全）；index 目标精确截断；快照只选 `idx ≤ target`；e2e 断言 post-target 不可见 |
| P6-R06 | P1 | python PITR 与 C++ WAL 格式再次漂移（magic/CRC） | PITR 假失败/假成功 | 修 `pitr_truncate_wal.py`；`wal_archive` 与真实 `WalLog` 交叉测试；e2e 模式 A 覆盖 python 路径 |
| P6-R07 | P1 | 路径穿越 / symlink 逃逸 / key 注入 | 越权写文件 | key 白名单字符 + 段校验；canonical containment；symlink 拒绝；单测覆盖 |
| P6-R08 | P1 | 校验缺失导致静默恢复坏数据 | 数据损坏被掩盖 | 下载 size+CRC32 + MANIFEST 双校验；WAL 逐记录 CRC；失败 exit 4 + `.corrupt` 隔离 |
| P6-R09 | P2 | Windows rename/共享冲突导致发布失败 | Windows 单测红 | `MoveFileExW(REPLACE_EXISTING)` + 3×10 ms 重试（沿用 snapshot_store 先例）；专测 |
| P6-R10 | P2 | CI 时长进一步超预算（现状 1025 s） | 门禁等待 | e2e 只在 full；测试数据 ≤ 4 MiB；单测总时长目标 < 10 s；S7 实测并登记 |
| P6-R11 | P1 | Phase 5 门禁退役造成"基线漂移无人守" | 兼容性承诺失效 | P6 门禁继承 U1/U2/U3 断言并每步跑；Phase 5 gate 保留为历史证据；S0 首跑全 PASS |
| P6-R12 | P1 | `object_store_uri` 语义从 error → 合法，既有测试/脚本预期改变 | 测试红/脚本行为变化 | 扩写 `startup_test`/`replica_config_test`；`RejectsObjectStoreUriUntilPhase6` 用例改名并拆分；`--check-config` golden 重拍并 review |
| P6-R13 | P2 | S3 需求蔓延（"顺便接个真 S3"） | 范围失控/CI 依赖网络 | 本文明确 OUT；`MakeObjectStore("s3://")` fail-fast；D1 决策；门禁断言 unsupported 文案 |
| P6-R14 | P1 | PITR 单节点恢复被误解为"集群级时间点" | 对外表述错误 | §7.1 语义表 + §11.3 不能声称；`PITR_INFO` 写 `restore_scope=single-node-archive` |
| P6-R15 | P2 | 凭据泄漏（日志/错误/配置） | 安全问题 | 凭据只从 env；日志只打变量名；单测断言 error 不含 secret；`config.h` 无 secret 字段 |

### 11.3 待 lead 决策（执行前拍板）

| # | 决策 | 选项 | 默认建议 |
|---|---|---|---|
| D1 | S3 Adapter 范围 | (a) 只做 unsupported stub + fail-fast（推荐）；(b) 用 `rclone` 子进程适配器（引入外部依赖，但能"演示"远端）；(c) 真 SDK（需网络/凭据，CI 不可测） | **(a)**；"S3 仅可选"= 接口留位 + 明确不支持 |
| D2 | 数据面是否直写对象存储 | (a) 慢（旁路 Archiver，推荐）；(b) 让 `SnapshotStore` 实现 `SnapshotBackend` 并在 `SnapshotService` 内切（需 rebaseline Phase 5 disk 25 哈希） | **(a)**；Plan B 若选 (b)，必须单列任务 + 重拍基线 |
| D3 | PITR 工具形态 | (a) 独立 `tools/bustub-pitr`（推荐）；(b) `bustub-replica` 子命令（main 职责变大） | **(a)** |
| D4 | `replicationd` 遇 `object_store_uri` | (a) 显式拒绝 exit 2（推荐，防静默忽略）；(b) warning 后忽略 | **(a)** |
| D5 | `kReplicationVersion` 0.4.0 → 0.5.0 | (a) 升（`--version`/日志可见变化，需门禁白名单）；(b) 不动 | **(b)** Phase 6 不动；与 release 节奏另定 |
| D6 | 对象存储保留/清理 | (a) 只增不删（推荐）；(b) 加 `pitr prune --keep N` | **(a)**；清理列 Phase 7 |

### 11.4 不能声称（Phase 6 完成报告的文字边界）

1. ❌ "对象存储/S3 可用"：Phase 6 只有 `LocalObjectStore`；s3 URI 明确 unsupported（S3 仅占位）。
2. ❌ "秒级 RPO / 任意时间点 PITR"：最终只支持 `--target-index`（计划中的 `--target-time` 未交付；WAL v1 无逐条时间戳，disk 冻结）。
3. ❌ "数据面直写对象存储"：快照/WAL 仍先落本地磁盘，对象存储是旁路镜像（Plan A）。
4. ❌ "生产级备份恢复 / 跨节点一致时间点"：恢复只选一个节点的归档，单节点启动；无在线切流/自动 failover。
5. ❌ "Windows PITR e2e 通过"：PITR e2e 是 POSIX-only（Windows 只跑 4 个新单测）。
6. ❌ "Phase 5 门禁 45/45 仍全绿"：Phase 6 替换门禁（P6 门禁继承 A/B/C 关键项）；Phase 5 gate 退役为历史证据。
7. ✅ 可以声称（P6-D1–D10 实测后，**按最终交付口径**）："`ObjectStore` Port + `LocalObjectStore` + `SnapshotArchiver` + WAL 归档 +
   `ReplicaArchiveService` + `file://` 本地 PITR 精确恢复落地；61 API / wire / disk 25 文件不变；50 target 不回退"。
   **注意**：`SnapshotBackend` Port、后台归档线程、C++ `bustub-pitr`、`--target-time` **未被交付**，不得写入"可以声称"。

---

## 12. 回滚链与文档回填（Phase 6）

### 12.1 回滚点（**最终实际口径**；计划快照见 §0.0.1）

| 回滚点 | 位置 | 内容 | 恢复方式 |
|---|---|---|---|
| **pre-S7 树（代码回滚点）** | 当前工作树 | S7 只跑验证 + 改文档；`source_manifest_{wsl,windows,final}` 一致 | 无需改动源码 |
| pre-S6 快照 | `%TEMP%\p6_s6_backup\`（33 文件 + `MANIFEST.sha256`） | 全部 Phase 6 修改文件 + S6 前内容 | `sha256sum -c` 后覆盖；删 S6 新增文件；reconfigure + `ci.sh --quick` |
| PITR before | `%TEMP%\p6_s4_backup\`（2 个脚本原文） | P0 修复前 `pitr_restore.sh` / `pitr_truncate_wal.py` | 覆盖 2 文件（回退后 PITR 不可用） |
| P0 探针 | `%TEMP%\p6_s4_work\evidence\` | 修复前失败/修复后成功样例 | 只读证据 |

> **计划中的 `artifacts/ci/p6_s0_baseline/`、`artifacts/rollback/p6_sN_*/`、`scripts/phase6/verify_phase6.py`
> 均未落地**（诚实登记为回滚证据缺口，见 28 §12 R-P6-11）。逻辑回退顺序（PITR/门禁 → 接入 → 归档模块 → 测试扩写）
> 见 [`28_Phase6完成报告.md`](28_Phase6完成报告.md) §13。

每次回退后必须：① `cmake -S . -B <build>` reconfigure（test 是 GLOB）；② `bash scripts/linux/ci.sh --quick`；
③ 若回退 PITR，确认 `pitr_test.py` 不再被 CI 引用。

### 12.2 文档回填清单（**最终实际口径**）

| 文档 | 回填内容 |
|---|---|
| `docs/整合/25_Phase6实施计划.md` | 本文件：`§0.0 Phase 6 最终状态回填`（计划 vs 实际、PITR/S3 修正、数字）+ §12 回滚/回填清单；正文保留计划时点快照 |
| `docs/整合/28_Phase6完成报告.md` | 新增：S1–S7 明细、最终数字（**50 target / 353 用例 / CI 16 阶段 / coverage**）、P0 修复、Windows、残余风险、回滚点、不能声称 |
| `docs/整合/00_总纲.md` | §1 目录表补 25–28；§3 能力边界数字更新为 **50 target / 353 用例**、对象存储/PITR/S3 口径 |
| `docs/整合/11_Phase1-6检查与剩余问题.md` | 头部状态 + §0 表 Phase 6 → ✅；§6 完成态；§7.2/§7.3 缺口更新；§8 数字回填；§9/§10 下一步与诚实边界 |
| `docs/整合/26_Phase6现状盘点.md` | `§0.0 Phase 6 最终状态回填`（盘点结论如何被采用/修正）；§4.6 缺陷最终状态；§4.7/§6.5/§8.5 完成态 |
| `docs/整合/27_Phase6_S6_S3可选适配.md` | §5 更新为**验收结论（PASS，占位口径）** + 最终验证证据 |
| `scripts/phase5/verify_phase5.py` / `scripts/linux/verify_phase5.sh` | **不修改**；在 P6 门禁注释与完成报告中登记"已由 P6 门禁继承 A/B/C 关键断言" |

---

## 附录 A：现状证据（本次只读读取/统计）

| 证据 | 位置 | 用途 |
|---|---|---|
| Phase 5 终态 | `docs/整合/24_Phase5完成报告.md`；`artifacts/ci/p5_s7/SUMMARY.md` | 46 target/283 用例/61 API/wire/disk 冻结口径 |
| disk 25 文件哈希 | `artifacts/ci/p5_s1_baseline/disk_format.sha256`；`scripts/phase5/verify_phase5.py:396-400` | P6-U2 的判据 |
| 61 API 基线 | `artifacts/ci/p5_s1_baseline/public_api_61.txt`；`scripts/phase5/verify_phase5.py` A 段 | P6-U3 的判据 |
| `SnapshotStore` 接口/格式 | `src/include/replication/snapshot_store.h:39-96`；`src/replication/snapshot_store.cpp:35-210,303-433`；现场 `artifacts/backup-verify/backup/snap-12/MANIFEST` | §2.2/§5 |
| `WalLog` 段格式/归档 | `src/replication/wal_log.cpp:32-34,109-149,158-203,549-604`；现场 `artifacts/backup-verify/node0/wal/wal-000000001.log`（`od` 前 4 字节 `WLS1`）、`CURRENT` | §2.4/§0 发现 1 |
| 记录格式单一实现 | `src/include/replication/wal_record.h:22-59`；`src/replication/wal_record.cpp` | `wal_archive` 复用解析 |
| 文件原子写/fsync | `src/include/replication/file_util.h:23-55`；`src/replication/file_util.cpp` | `LocalObjectStore` 复用 |
| 配置预留 | `src/include/replication/config.h:86-87`；`src/replication/config.cpp:185-187`；`src/replication/startup.cpp:269-272` | §2.5/§6 |
| Builder 插入点 | `src/bustub_replica/replica_builder.cpp:343-357`（B4 建组件）、`:392`（SetSnapshotStore）、`:450-459`（移交 owned runtime） | §5.5/§10.6 |
| App 生命周期 | `src/bustub_replica/replica_app.cpp:156-225`（Start）、`:247-259`（Rollback）、`:265+`（Stop）；`replica_app.h:164-182`（`ReplicaOwnedRuntime`） | Archiver 接入 |
| 归档/备份脚本 | `scripts/linux/{sync_archive_object_store,backup_snapshot,restore_snapshot,backup_sql_snapshot,verify_backup,pitr_restore}.sh`、`pitr_truncate_wal.py` | §2.1 |
| PITR 缺陷 | `scripts/linux/pitr_truncate_wal.py:44`（`b"WALR"`）vs `src/replication/wal_log.cpp:32,287`（`WLS1`）；`artifacts/backup-verify/node0/wal/wal-000000001.log` | §0 发现 1 |
| SQL 快照可恢复性 | `src/bustub_replica/sql_state_machine.cpp:679-746`（SQP5 序列化，含 DB 字节）、`:748-878`（Restore） | §7.3 |
| 工具链 | `tools/raftctl/raftctl.cpp:43,139,277-303`（`--snapshot`）；`tools/bustub-sql-client/main.cpp:54-72` | e2e |

## 附录 B：只读复现命令（本次盘点用）

```bash
# 1) 对象存储代码现状（应只看到 config/startup 三处）
grep -rn "object_store\|ObjectStore" src tools --include=*.h --include=*.cpp

# 2) 对象存储/PITR 脚本与 CI 覆盖
ls scripts/linux/*object* scripts/linux/*pitr* 2>/dev/null
grep -n "pitr\|object" scripts/linux/ci.sh || echo "no pitr/object stage"

# 3) PITR 段头 magic 不一致（脚本 WALR vs 真实 WLS1）
od -An -c -N 24 artifacts/backup-verify/node0/wal/wal-000000001.log
grep -n 'b"WALR"' scripts/linux/pitr_truncate_wal.py
grep -n "kSegmentMagic" src/replication/wal_log.cpp

# 4) disk 25 文件哈希口径
wc -l artifacts/ci/p5_s1_baseline/disk_format.sha256
grep -n "C1 U3 disk" scripts/phase5/verify_phase5.py

# 5) 61 API / 配置字段 / target 数
grep -n "public_api_61" scripts/phase5/verify_phase5.py
grep -n "NEW_CONFIG_FIELDS" -A 16 scripts/phase5/verify_phase5.py
grep -n "^TARGETS=" scripts/linux/ci.sh

# 6) Builder/App 插入点
grep -n "MakeWalLog\|snapshot_store\|SetSnapshotStore\|ReplicaOwnedRuntime" src/bustub_replica/replica_builder.cpp
grep -n "txn monitor\|RollbackStart\|archiver" src/bustub_replica/replica_app.cpp

# 7) 快照/WAL 磁盘契约（只读）
cat artifacts/backup-verify/backup/snap-12/MANIFEST
cat artifacts/backup-verify/node0/wal/CURRENT
```

## 附录 C：术语与命名

| 术语 | 含义 |
|---|---|
| ObjectStore Port | 对象存储的窄接口（Put/Get/List/Delete/Exists/URI）；实现 = `LocalObjectStore`（S3 = 可选项，默认 unsupported） |
| SnapshotBackend Port | 快照持久化接口；Phase 6 = 适配器 + 对象存储组合，**不接管** `SnapshotService` 写路径 |
| 旁路归档 | Archiver 线程从"已发布、不可变"的本地快照代/已封存 WAL 段读取并上传；不进入 Raft 锁/apply 路径 |
| 归档水位 | 最近一次成功上传的 WAL 末索引；PITR 的 index 目标不能超过它（exit 5） |
| 段边界时间恢复 | `--target-time` 解析到"在 T 前已完整归档的最后一段的末索引"；粗粒度但不会越界 |
| 幂等上传 | 同对象内容重复上传安全（原子覆盖 + MANIFEST/CRC 校验 + 跳过已一致对象） |
| `PITR_TIMELINE` | 对象存储侧的追加式"归档事件"清单；`--target-time` 的唯一映射来源 |
| Plan A / Plan B | A = 零改动 `SnapshotStore`、旁路归档（本文默认）；B = 让 `SnapshotStore` 实现 Port 并在 `SnapshotService` 内切（需 rebaseline Phase 5 disk 门禁，默认不做） |
| 代码回滚点 | `artifacts/rollback/p6_sN_<date>/`（仓库无 git，文件快照 + SHA256SUMS） |

> **术语最终修正（2026-11-28，以 [`28_Phase6完成报告.md`](28_Phase6完成报告.md) 为准）**：
> - `SnapshotBackend Port`：**未交付**；最终用 `SnapshotArchiver` + `ReplicaArchiveService` 取代。
> - "Archiver 线程"：**不存在**；`ReplicaArchiveService::ArchiveNow()` 是同步显式 API，无后台线程。
> - `--target-time` / `PITR_TIMELINE` / `段边界时间恢复`：**未交付**；最终只支持 `--target-index`。
> - "归档水位/exit 5"：最终退出码语义为 5 = WAL 缺段/不连续（不是水位）。
> - "代码回滚点 `artifacts/rollback/p6_sN_*`"：**未落地**；实际回滚点为 `%TEMP%\p6_s6_backup\` 等（§12.1）。
