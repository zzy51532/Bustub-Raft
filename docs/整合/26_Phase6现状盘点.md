# 26 Phase6 现状盘点（ObjectStore / WAL 归档 / PITR 只读盘点）

> **性质**：只读盘点。除新增本文档外，**未修改任何源码、CMake、脚本、构建产物**；所有运行时探针都只在仓库外的 `%TEMP%/p6probe` 目录、以及仓库已有 `artifacts/` 只读数据上执行，没有向仓库写入探针产物。
> **基线**：当前工作树（Phase 5 完成报告之后；与 `docs/整合/11_Phase1-6检查与剩余问题.md` 的 "Phase 1–5 完成；Phase 6 未开始" 口径一致）。
> **盘点时间**：2026-11-28 08:34–08:50（Asia/Shanghai）。
> **Phase 6 定义来源**：`docs/整合/11_Phase1-6检查与剩余问题.md:218-236`（§6 Phase 6：对象存储 Port 未开始）、`docs/整合/10_PortsAdapters具体改造方案.md:231-248`（`ObjectStore` 接口草图 + `LocalObjectStore`/`S3ObjectStore`/`RcloneObjectStore`）、`docs/整合/22_Phase5实施计划.md:499`（`object_store_uri` "非空即 error"）、`docs/整合/24_Phase5完成报告.md:236-237`、`:394`（`replicationd` 迁移列为 Phase 6 项）。
> **行号口径**：全部为当前工作树行号；关键文件长度见附录 B。
> **证据分级**：**A** = 源码/CMake/脚本直接可见；**B** = 仓库内测试覆盖；**C** = 本次运行时探针（附录 A）；**D** = 文档口径/推断。
> **配套文档**：`docs/整合/25_Phase6实施计划.md`（并行产出的 Phase 6 实施计划；本文只做现状盘点，不评价计划本身）。

---

## 0.0 Phase 6 最终状态回填（2026-11-28 10:25 实施完成；11:19 S7 全量验证收口）

> 本文是 08:34–08:50 的**只读盘点快照**；08:56 起 Phase 6 S1–S7 已实施。本节记录"盘点结论如何被采用/修正"，
> 最终状态、数字与证据以 [`28_Phase6完成报告.md`](28_Phase6完成报告.md) 为准。

### 0.0.1 §0 十条结论的最终状态

| §0 条目 | 盘点时点结论 | 最终状态（2026-11-28） |
|---|---|---|
| 1 `ObjectStore` 不存在 | 全仓 0 命中 | **已补齐**：`object_store.h/cpp`（172/519）+ `local_object_store.h/cpp`（95/839）+ 工厂/URI/key + 26 例单测 |
| 2 快照本地 2 代、无列表接口 | 成立 | 成立（未改 `SnapshotStore`）；归档侧用目录扫描 + `ARCHIVE_META` 旁路实现 |
| 3 WAL 归档只有本地 copy、无校验/清单 | 成立 | `wal_log.cpp` 保持不动（disk 冻结）；新增 `wal_archive` 只读严格校验 + manifest（CRC32/SHA-256）+ `CopyTo`/`FetchFrom` |
| 4 `--archive-dir` 仅 `bustub-replica` 接线 | 成立 | 成立（`replicationd` 仍未迁移）；另加 `--object-store-uri`/`--archive-prefix`，但**无归档触发点** |
| 5 `sync_archive_object_store.sh` 外部 CLI | 成立 | 未改（保留为 deprecated 过渡）；新能力在 C++ 侧 |
| 6 PITR 脚本不可用（P0-1/P0-2） | 成立 | **已修**（P0-1/P0-2/P0-3 + P1-1/P1-3）；`pitr_test.py` 15 例 e2e |
| 7 不恢复 `hard_state`、term 回退 | 成立 | **已修**（HST1：`term=max(snapshot last_term, WAL max term)`、`voted_for=-1`；恢复节点 term 不回退） |
| 8 配置占位、非空即 error | 成立 | **语义变更**：`object_store_uri` 合法即启用（27→28 字段，+`archive_prefix`）；只做格式校验，Builder 阶段 fail-fast |
| 9 测试缺口集中 | 成立 | **部分补齐**：4 个新 target 67 例 + PITR e2e 进 CI；仍缺对象存储指标/S3 真实测试 |
| 10 需新增远多于复用 | 成立 | 实际 17 个新文件、约 7.8k 行（含测试），符合判断 |

### 0.0.2 缺陷清单（§4.6）最终修复状态

| 编号 | 最终状态 | 证据 |
|---|---|---|
| P0-1 `WLS1` magic | **已修** | `pitr_truncate_wal.py` `SEG_MAGIC=b"WLS1"`（0x31534C57）；`test_bad_segment_magic_rejected` |
| P0-2 快照摊平 | **已修** | `pitr_restore.sh` 保持 `snap-<N>/` 布局并断言；`CURRENT.base_index==snapshot_index` 自检 |
| P0-3 无 `hard_state` | **已修** | HST1（term 不回退、`voted_for=-1`）；`test_hard_state_prevents_term_rollback` |
| P1-1 无 `index==target` 断言 | **已修** | 截断后断言 `last_index==target`；归档提前结束 exit 7 |
| P1-2 `target==snapshot` 应合法 | **未采用**（有意） | 仍 exit 4；`test_target_equal_snapshot_rejected` 锁定 |
| P1-3 不校验 CRC/连续性 | **已修** | 段头 CRC / 记录 CRC / 段连续性；坏归档 exit 5/6 |
| P1-4 无归档生产者/retention | **部分** | C++ 归档服务已提供；仍无自动触发、无 retention |
| P1-5 快照复制前不校验/半成品 | **部分** | 输出目录策略 + 失败清理；预存目录只清本次已知产物 |
| P2-1..P2-4 | **已修/部分** | target 正整数校验；`PITR_INFO` 字段扩展；只保留 `(snapshot, target]`；单节点假设仍在 |

### 0.0.3 PITR / S3 最终口径（与 §4.7、§6.4 对照）

- PITR 最终形态 = **Python 工具链 + C++ 归档服务 Fetch API**，**不是** C++ `bustub-pitr` 工具；
  只支持 `--target-index`（**无 `--target-time`/`PITR_TIMELINE`**）；`pitr_restore.sh` 只读**本地目录**归档。
- S3 最终 = **编译期占位**：`BUSTUB_ENABLE_S3` 默认 OFF；`=ON` 只编译 `s3-placeholder`（全 I/O unsupported）；
  不引 SDK、不联网、不读凭据。"S3 可选但未实现"的盘点判断在最终交付中仍成立（且更严格：连 SDK 都不引入）。
- 数据面不变量：disk 25 文件 **25/25 sha256 不变**、61 API **逐字不变**（`verify_phase6.sh` PASS）。

### 0.0.4 §8.5 完成定义（DoD 建议）最终对照

| # | §8.5 建议 | 最终 |
|---|---|---|
| 1 | ObjectStore Port + LocalObjectStore；S3 无 SDK 则显式 unsupported | ✅（4 文件 172/519/95/839 行；S3 占位） |
| 2 | 快照上传 + WAL 归档 sink 端到端；失败不删本地/不推进 base | ✅（旁路只读；失败不影响数据面） |
| 3 | PITR 从本地归档恢复：布局/WAL 截断/`hard_state` | ✅（Python 工具链 15 例）；对象存储→本地仅有 C++ API |
| 4 | 配置/CLI 两入口一致；`object_store_uri` 语义；未知 scheme fail-fast | ✅（28 字段；`bustub-replica` +2 flag；`replicationd` 只校验 + warning） |
| 5 | 指标：上传/下载/失败/延迟/落后量可见 | ❌ **未做**（`/metrics` 仍 60 名） |
| 6 | 测试最小集 + CI PITR 端到端 + `lint_docs` | ✅（50 target；`p6 pitr e2e` 阶段；lint 66 文件） |
| 7 | 文档回填 | ✅（本文件 §0.0 + 28 + `00`/`11`/`25`/`27`） |

---

## 0. 结论速览

> **最终状态见 §0.0**：以下 10 条是 08:4x 盘点时点结论；第 1/6/7/8/9 条已被 Phase 6 实施改变，
> 阅读时以 §0.0 与 [`28_Phase6完成报告.md`](28_Phase6完成报告.md) 为准。

1. **没有 `ObjectStore` 抽象，也没有任何实现文件**：`src/`、`tools/`、`test/` 全仓 `ObjectStore` 命中为 0（只有配置字段名 `object_store_uri`，见 §5/§6）。对象存储目前**完全是脚本级过渡**（`sync_archive_object_store.sh`）。
2. **快照是本地 v2 世代目录**：`SnapshotStore` 负责 `snap-<index>/{MANIFEST,state.bin}` 的原子保存/加载；默认只保留最近 **2 代**；**没有公开的"列出所有代"接口**（`Scan()` 是 private），**没有"删除/导出前先归档"的钩子**，GC 删除时历史快照直接 `remove_all`。
3. **WAL 归档 = 本地目录 copy**：`WalLog::TruncateBefore` 在删除旧段前，若配置了 `archive_dir`，把 `wal-*.log` 复制到该目录（跳过已存在的目标文件），复制失败则不删段、不推进 `base_index`（失败语义正确）；但归档**没有 fsync/原子发布/校验和/manifest/保留策略**，且归档目录**只写不读**——恢复路径完全不看它。
4. **`--archive-dir` 只在 `bustub-replica` 接线**（`options.cpp:126` → `ReplicaConfig.archive_dir` → `replica_builder.cpp:346-348`）。`replicationd` 的配置文件里 `archive_dir` 能解析、能校验，但**从不调用 `SetArchiveDir`**（`replicationd.cpp` 全文 `archive` 命中 0）——即"配了也不归档"，PITR 存在假安全。
5. **`sync_archive_object_store.sh` 是"外部 CLI 编排"，不是对象存储实现**：顺序为 `rclone` → `aws s3`（仅当 target 是 `s3://`）→ 本地 `rsync` 镜像；三者都是破坏性 sync；`rclone` 存在时会**抢在 `aws` 分支之前**处理 `s3://...`（rclone 语法里这不是合法 remote），本机没有 rclone/aws/rsync 时连"本地镜像"都会在已建目标目录后以 127 失败。无测试、无 CI、无 scheme 校验。
6. **PITR 脚本当前不可用**：`pitr_truncate_wal.py` 把**段头 magic 当成 `WALR` 校验**，而真实分段 WAL 段头是 **`WLS1`**（`wal_log.cpp:32`，`artifacts/backup-verify` 实测一致）→ 真实归档第一个段就 `bad segment magic` 退出；即使修掉 magic，`pitr_restore.sh:39` 把快照**摊平**复制到 `$OUT/snap/`，`SnapshotStore` 扫不到 `snap-<N>` 目录 → 恢复报 `snapshot is older than the compacted wal`（附录 A 已实测复现）。
7. **PITR 还缺恢复 correctness 前置**：脚本不恢复 `hard_state`（term/votedFor），实测恢复出的节点 `log=12 term=0` 而快照 `last_term=3`；`StartElection` 不校验 `currentTerm >= last_log_term`（`raft_node.cpp:984-1004`）→ term 回退；脚本也不校验"最后复制到的 index == target"（可能静默少恢复到更早的点）。
8. **配置占位齐全、但只是 fail-fast**：`ReplicaConfig` 27 字段里 `object_store_uri` 默认空，**非空即 error**（`startup.cpp:269-272`），`bustub-replica` 无对应 CLI、`replicationd` 配置文件可解析但同样被拒绝；目录校验 `ValidateConfig` 是唯一入口（会创建/探测目录，`startup.cpp:102-136`）。
9. **测试缺口集中**：SnapshotStore/WAL 核心有较完整单测（`snapshot_state_test` 10 例、`wal_log_test` 15 例等，见 §7.1），但**WAL 归档路径 0 测试**（全仓 `SetArchiveDir` 在 `test/` 下 0 命中）、**PITR 脚本 0 测试**、**对象存储 0 测试**、**sync 脚本 0 测试**；CI 46 个 target 中只有 `verify_backup.sh`（在线快照备份，`ci.sh:99`）覆盖备份，不覆盖 PITR/对象存储。
10. **Phase 6 需要"新增"远多于"复用"**：可复用的骨架是 SnapshotStore 原子发布 + 世代/MANIFEST 格式、WalLog 段命名/CURRENT 格式/GC 失败语义、`ValidateConfig` 校验入口、`ReplicaBuilder` B4 装配点、`raftctl --snapshot` 触发、backup/restore 脚本的 CRC 校验；必须新增 `ObjectStore` Port、Local/S3 Adapter、Snapshot 上传与 GC 前归档钩子、WAL 归档 sink、PITR 恢复工具（或修复脚本）、归档元数据/manifest、配置字段/CLI/指标/测试（§8）。

> **一句话诚实状态**：Phase 6（对象存储 Port + PITR 端到端）**未开始**；当前对象存储是外部 CLI 过渡，WAL 归档是本地目录 copy，PITR 脚本在真实格式下不可用；文档/面试材料中"PITR 已完成"的口径需要下调（见 §4.7、§7.2）。

---

## 1. SnapshotStore / SnapshotFile：保存 / 加载 / 列表 / GC 与目录布局

### 1.1 类与文件总览

| 类 | 头文件 | 实现 | 定位 |
|---|---|---|---|
| `SnapshotStore`（v2） | `src/include/replication/snapshot_store.h:39-96`（98 行） | `src/replication/snapshot_store.cpp:1-552` | "一代快照 = 一个目录"，存放**状态机序列化后的状态**，按 index 命名，原子发布 |
| `SnapshotFile`（v1） | `src/include/replication/snapshot_file.h:35-49`（51 行） | `src/replication/snapshot_file.cpp:1-165` | 单文件快照，内容是**日志前缀**（`1..last_index` 的 `WalEntry`）；历史/兼容路径 |

`SnapshotStore` 的注释明确了与 v1 的差异：v1 只能存日志前缀，v2 存状态机状态（`snapshot_store.h:23-38`）。两者**都是本地文件系统实现**，构造参数只有路径（`snapshot_store.h:41`、`snapshot_file.h:37`），没有任何 backend/URI 参数。

### 1.2 目录布局与 MANIFEST

代码布局（`snapshot_store.h:26-29`、`snapshot_store.cpp:161-173`）：

```text
<snapshot_dir>/
  snap-<last_index>/            # 一代快照（目录名 = MANIFEST 里的 last_index）
    MANIFEST                    # 文本，见下
    state.bin                   # 状态机序列化字节（SQL 模式是 SQP5 物理快照，见 §8.4 第 5 条）
  snap-<last_index>.tmp/        # 保存中的临时目录；崩溃后由 CleanupBroken 清掉
  take-<index>.bin              # SnapshotService 序列化临时文件（见 §1.3/§1.6）
```

MANIFEST 字段（`snapshot_store.cpp:182-187` 写、`:236-247` 读）：

```text
version=2
last_index=<index>
last_term=<term>
state_bytes=<size>
state_crc=<8 位小写 hex>
```

仓库内真实样例（`artifacts/backup-verify/backup/snap-12/MANIFEST`，C 级证据）：

```text
version=2
last_index=12
last_term=3
state_bytes=124
state_crc=f073ccc1
```

同目录的 `backup.meta` 记录了 `snapshot_index=12`、`source_snapshot_dir=.../node0/snap`、`created_at_utc`、`note=online snapshot backup; RPO=snapshot trigger time; not PITR`（`artifacts/backup-verify/backup/backup.meta`）。`artifacts/backup-verify/node0/snap/snap-12/` 与 `artifacts/backup-verify/restore/snap/snap-12/` 也是同布局。

### 1.3 保存接口

| 接口 | 声明 | 实现 | 语义与失败行为 |
|---|---|---|---|
| `Save(last_index, last_term, const std::vector<char> &state, std::string *error)` | `snapshot_store.h:47` | `snapshot_store.cpp:136-210` | 整份状态在内存：`last_index<=0` 直接失败（`:137-142`）；`latch_` 串行（`:143`）；测试钩子 `fail_saves_`（`:144-150`）；写 `tmp/state.bin`（`WriteFileSynced`）+ `tmp/MANIFEST`（`:176-194`）；`SyncDirectory(tmp)`（`:195`）；`RemoveAllPublishedPath(final)` + `rename` 原子发布（`:198-206`）；`SyncDirectory(dir)`（`:206`）；最后 `CleanupOlderThan(Scan())`（`:208`） |
| `SaveFromFile(last_index, last_term, const std::string &state_path, std::string *error)` | `snapshot_store.h:53` | `snapshot_store.cpp:303-433` | 流式：1 MiB buffer 边读边算 CRC（`:355-379`），fsync（`:388-406`），写 MANIFEST（`:407-420`），原子发布（`:422-430`），GC（`:431`）。**不把整份状态读进内存**，是 SQL 大快照/安装快照的路径（`snapshot_service.cpp:75`、`:418`） |
| `SetFaultInjection(int fail_next_saves)` | `snapshot_store.h:79` | 头文件内联 + `snapshot_store.cpp:144-150` | 测试钩子：接下来 N 次 Save/SaveFromFile 直接失败，用于验证"快照失败不得回收 WAL/不得改状态机"（`fault_injection_test.cpp:161`） |

补充语义：
- **同一 index 重复保存**：先 `remove_all(final_path)` 再 rename（`snapshot_store.cpp:198-199`），后者覆盖前者；实现不校验 `last_term` 单调性。
- **发布顺序**：先 fsync 临时目录，rename 后再 fsync 父目录（`snapshot_store.cpp:195/206`）；Windows 上 `remove_all/rename` 有 3 次重试 + 10 ms 间隔（`snapshot_store.cpp:48-100`），Linux 保持单次调用语义。
- **没有上传/回调参数**：保存完成后只有本地 GC，没有任何"保存成功后通知外部存储"的钩子；`Directory()`（`snapshot_store.h:67`）是外部拿到路径的唯一入口。

### 1.4 加载接口

| 接口 | 声明 | 实现 | 语义 |
|---|---|---|---|
| `Load(int *last_index, int *last_term, std::vector<char> *state, std::string *error)` | `snapshot_store.h:50` | `snapshot_store.cpp:480-491` | 只认**最新一代**；最新一代损坏就报错，**绝不悄悄退回旧快照**（注释 `:489`）。校验：MANIFEST 版本=2（`:249-254`）、目录名与 `last_index` 一致（`:255-260`）、有 `state_crc`（`:261-266`）、`state.bin` 大小（`:269-274`）、CRC（`:291-296`） |
| `LatestStatePath(int *last_index, int *last_term, std::string *state_path, std::string *error)` | `snapshot_store.h:56` | `snapshot_store.cpp:435-478` | 返回最新一代 `state.bin` 的**路径/大小信息**，给发送端按块读；只读 MANIFEST 的 `last_index/last_term/state_bytes`，校验 index 与目录名、`state_bytes>0`、文件存在（`:453-467`） |
| `LatestIndex()` | `snapshot_store.h:59`（inline 声明，实现 `:493-497`） | — | 0 = 没有快照 |
| `SizeBytes()` | `snapshot_store.h:65` | `snapshot_store.cpp:504-513` | **只统计最新一代** `state.bin+MANIFEST` 字节，不是全部代 |
| `Directory()` | `snapshot_store.h:67` | inline | 返回构造时的目录字符串 |

加载的调用方（恢复链）在 `raft_node.cpp:342-392`：`LatestStatePath` 成功 → `StateMachineHost::RestoreFromFile`；失败则回退 `Load` + `Restore`；恢复完成后 `snapshot_service->SetPosition(base_index, state_size)`（`raft_node.cpp:389-391`）。`InstallChunk` 的发布路径见 `snapshot_service.cpp:418`（先 restore、再 publish、最后 `install_base`，`snapshot_service.cpp:363-431`）。

### 1.5 "列表"接口：实际上不存在

| 需求 | 现状 | 证据 |
|---|---|---|
| 列出所有快照代 | **无公开接口**；`Scan()` 是 private | `snapshot_store.h:87`（`auto Scan() const -> std::vector<Generation>` 在 `private:` 段内，`:81-90`） |
| 知道最新一代/代数/体积 | `LatestIndex()` / `GenerationCount()` / `SizeBytes()` | `snapshot_store.h:59-65`；`snapshot_store.cpp:493-513` |
| 判定"第 N 代是否完整" | 只有 `Load()`（最新一代）与 `CleanupBroken()`（只删 tmp/缺 MANIFEST） | `snapshot_store.cpp:480-550` |
| 外部脚本列表 | 各脚本自己 glob `snap-*` / 读目录：`pitr_restore.sh:28-34`、`backup_snapshot.sh:72-83`、`restore_snapshot.sh:27-30` | 没有共享的 `ListGenerations()` 实现 |
| 导出/复制一代快照 | 无 API；脚本用 `cp -a`（`backup_snapshot.sh:83`、`restore_snapshot.sh:40`） | 同上 |

结论：**Phase 6 若需要"远端列出快照/按 index 拉取"，必须新增接口**，不能复用（本地 `Scan` 连 public 都不是）。

### 1.6 GC 接口与删除时序

| 接口/行为 | 位置 | 语义 |
|---|---|---|
| 默认保留代数 `keep_generations_{2}` | `snapshot_store.h:94` | 默认 2 代 |
| `SetKeepGenerations(std::size_t)` | `snapshot_store.h:70` | 测试/调优用（`<1` 夹到 1）；**`ReplicaConfig` 没有对应字段**（全仓仅 `snapshot_store.h:70` 一处声明，生产与测试均未调用 → 等于硬编码保留 2 代） |
| `CleanupOlderThan(const std::vector<Generation>&)` | `snapshot_store.cpp:515-524` | 超过 `keep_generations_` 的最老代 `remove_all`；**错误被 `std::error_code ignored` 吞掉**（`:521-522`） |
| 调用点 | `snapshot_store.cpp:208`（Save）、`:431`（SaveFromFile） | 只在**成功发布新一代之后**调用；失败保存不会触发删除 |
| `CleanupBroken()` | `snapshot_store.h:73`；实现 `snapshot_store.cpp:526-550` | 扫描目录：删 `snap-*.tmp`、删缺 `MANIFEST` 的 `snap-*` 目录；返回删除个数。启动装配时调用：`replica_builder.cpp:352-353`、`replicationd.cpp:350-355` |

**GC 相关缺口（Phase 6 必须处理）**：
1. **删除前无归档钩子**：`CleanupOlderThan` 直接 `remove_all`，不通知任何 backend；本地只保留 2 代意味着"第 3 代以前"的本地快照会在下一次 Save 时永久消失（`snapshot_store.cpp:515-524`）。对象存储/异地归档必须在删除前完成，否则 PITR 的快照侧会出现空洞。
2. **无 list/遍历 API**：外部无法知道"这次删除的是哪一代"（只有内部 `Generation` 结构）。
3. **无指标**：删除数量、保留代数、被删字节都没有指标/日志。
4. **临时文件无人清**：`SnapshotService` 在快照目录内写 `take-<up_to>.bin`（`snapshot_service.cpp:69-70`），成功后 remove（`:76`）；若 `SerializeToFile` 抛异常/进程崩溃，该文件会残留，而 `CleanupBroken` 只处理目录（`snapshot_store.cpp:533-548`），文件级垃圾没有清理路径。
5. **保留代数不可配**：`SetKeepGenerations` 无配置来源；运维无法"本地留 2 代、远端留 N 天"。

### 1.7 v1 `SnapshotFile`（兼容/迁移路径）

| 项 | 内容 | 证据 |
|---|---|---|
| 文件格式 | `magic(4='SNP1'), version(1), reserved(3), last_index(4), last_term(4), count(4), count×{term(4), lsn(8), len(4), payload(len)}, crc32(4)` | `src/include/replication/snapshot_file.h:29-32`；常量 `snapshot_file.cpp:27-31` |
| 写 | `Write()` 先组 buffer、算 CRC，再 `file::WriteFileAtomic`（tmp→fsync→rename） | `snapshot_file.h:42`；`snapshot_file.cpp:51-94`（原子写 `:87`） |
| 读 | `Read()` 校验 magic/version/CRC、上限 1e6 条 / 单条 1 MiB | `snapshot_file.h:43`；`snapshot_file.cpp:96-163` |
| `Exists()/Path()` | 文件是否存在 / 路径 | `snapshot_file.h:44-45` |
| 当前使用者 | `ReplicatedWal`（遗留 harness：`replicated_wal.cpp:772/836/851/876/882`）、`RaftNode` v1 回退（`raft_node.cpp:393-413`）、`replicationd --snapshot`（`replicationd.cpp:388-392`）、迁移命令 `--import-v1-snapshot`（`replicationd.cpp:238-273`）、`compaction_test.cpp:87` | — |
| `bustub-replica` | **不使用** v1（`MakeReplicaConfig` 只设 `snapshot_dir`，`options.cpp:179`；builder 只创建 `SnapshotStore`，`replica_builder.cpp:352`） | — |

结论：Phase 6 的对象存储不需要 v1 兼容（除非要恢复历史 v1 数据）；`--import-v1-snapshot` 是既有的"导入到 v2 世代"工具，可复用为"从任意来源恢复一代快照"的形态参考。

### 1.8 并发/持久化契约小结

- `SnapshotStore` 内 `mutable std::mutex latch_`（`snapshot_store.h:92-94`），`Save/Load/LatestIndex/GenerationCount/SizeBytes/LatestStatePath/CleanupBroken` 全部加锁；`Scan()` 在锁内被调用。
- 保存路径的落盘顺序：`state.bin` fsync → `MANIFEST` fsync → `fsync(tmp 目录)` → rename → `fsync(dir)`（`snapshot_store.cpp:176-206`），保证任何时刻磁盘上都有一份完整快照（设计注释 `snapshot_store.h:31-34`）。
- 加载路径"只认最新代"（`snapshot_store.cpp:489`），避免回退到更旧快照后重放已被压缩的日志。

### 1.9 与 Phase 6 的直接关系

- **可直接复用**：MANIFEST/CRC/原子发布语义、`SaveFromFile` 流式写、`LatestStatePath` 给上传端读文件、`CleanupBroken` 启动清理、`ReplicaBuilder` B4 的 `SnapshotStore` 所有权（`replica_builder.cpp:352-353`、`replica_app.h:175` 的 `ReplicaOwnedRuntime::snapshot_store`）。
- **必须新增**：`ListGenerations()`（或 `SnapshotBackend::List`）、`ArchiveBeforeDelete` 钩子、远端拉取后的 `ImportGeneration`（可由 `SaveFromFile` + 来源 index/term 组成）、上传/下载失败的可观测性。

---

## 2. WAL archive / GC 与 `--archive-dir` 实现

### 2.1 分段 WAL 的磁盘布局与 `CURRENT`

| 项 | 内容 | 证据 |
|---|---|---|
| 目录布局 | `<data_dir>/CURRENT` + `<data_dir>/wal-<start:09d>.log` | `wal_log.h:26-40`；命名 `wal_log.cpp:271-277`（`width(9)`、`fill('0')`） |
| 段文件头 | 20 B：`magic(4='WLS1'), version(1), reserved(3), start_index(4), base_term(4), crc(4)`；`crc = Crc32(header[0..16])` | `wal_log.cpp:32-34`、`:286-291`；解析 `:175-188` |
| 记录头 | 24 B：`magic(4='WALR'), version(1), reserved(3), term(4), lsn(8), payload_len(4)` + payload + `crc32(4)` | `src/include/replication/wal_record.h:25-35`（`kFormatWalR = 0x524C4157`） |
| 逻辑下标 | 段内第 j 条记录 index = `start_index + j`（隐式） | `wal_log.h:37-39`、`wal_log.cpp:410-415` |
| `CURRENT` 内容 | `version=1` / `base_index=<n>` / 每段一行 `segment=<start>:<path>` | 写：`wal_log.cpp:109-149`；读：`:92-107`（**只解析 `base_index`**，段列表以目录扫描为准，注释 `:63-64`） |
| 真实样例 | `artifacts/backup-verify/node0/wal/CURRENT`：`version=1`、`base_index=12`、`segment=1:/mnt/c/.../wal-000000001.log`（Linux 构建写入的绝对路径） | A 级（仓库产物） |

补充：
- `WalLog::Open` 每次启动都会重新扫描目录并 `SaveManifest` 重写 `CURRENT`（`wal_log.cpp:54-90`、`:89`），所以 `CURRENT` 里的绝对路径只是提示，**迁移目录后仍可恢复**。
- 段文件按文件名排序扫描（`wal_log.cpp:151-199`，`:166`），`width(9)` 保证 10 亿内字典序=数值序。
- 单文件 `WalFile`（`src/include/replication/wal_file.h:31`，magic `WAL1`）是遗留/测试后端；`WalLog` 是产品形态（`wal_log.h:26-40`）。

### 2.2 GC 触发链（谁在什么时候回收 WAL）

```text
快照成功落盘（SnapshotService::TakeSnapshot，saved_new=true）
  → compact_raft_log(index)                      snapshot_service.cpp:43-50
  → compact_wal(index)                           snapshot_service.cpp:47-49
    → ReplicaServer 构造时注入的 lambda          tcp_transport.cpp:1142
      → ReplicaServer::CompactWal                tcp_transport.cpp:1351
        → RaftNode::CompactWal                   raft_node.cpp:309-327
          → WalWriter::TruncateStorage           wal_writer.h:83
            → 异步任务 Task{truncate=true}       wal_writer.cpp:265-269
              → WalStorage::TruncateBefore       wal_storage.h:58（虚接口）
                → WalLog::TruncateBefore          wal_log.cpp:549-604
```

关键点：
- **只有"真正保存了新一代快照"才回收**（`saved_new`，`snapshot_service.cpp:43`；注释 `:40-42`）；保存失败/幂等早退不回收。
- `WalStorage::TruncateBefore` 默认是**空操作**（`wal_storage.h:54-62`），单文件 `WalFile` 不实现 GC；只有 `WalLog` 有意义。
- 回收/归档与写操作在 `WalWriter` 同一 IO 线程串行（含截断的批次按顺序执行，`wal_writer.cpp:246-282`），不会与 append 抢文件。
- **`SnapshotService` 忽略 `compact_wal` 的返回值**（`snapshot_service.cpp:47-49`；`RaftNode::CompactWal` 返回 bool 但调用处未检查）——GC/归档失败只会体现在 `persist_errors` 指标与 `wal_gc_fail` 日志（`raft_node.cpp:314-318`），快照调用方仍看到成功；若之后没有新的快照（`TakeSnapshot` 在 `up_to <= LatestIndex` 时早退，`snapshot_service.cpp:61-63`），失败不会被主动重试。

### 2.3 `TruncateBefore` 的精确语义

`WalLog::TruncateBefore(index, error)`（`wal_log.cpp:549-604`）：

1. `new_base = max(base_index_, index)`（`:553`）。
2. **只有 1 个段时**：不删任何段，仅推进 `base_index_` 并写 `CURRENT`（`:554-557`，注释"活动段永远保留"）。
3. 多段时：对每一段计算 `end_index = start_index + records - 1`；**非活动段且 `end_index <= index`** 才处理（`:559-563`）；活动段（最后一段）永远保留。
4. 需要回收的段：若配置了 `archive_dir_`：
   - `create_directories(archive_dir_)`（`:566`），失败 → 返回 false（`:567-572`）；
   - 目标 = `archive_dir_ / 源段文件名`（`:573-574`）；
   - 目标已存在则**跳过复制**（`:575`），否则 `copy_file(... copy_options::none)`（`:576`）；
   - 复制失败 → 返回 false（`:578-583`）——**此时不删源段**；
5. 删除源段（`:585-593`），失败 → 返回 false；
6. 全部成功后才 `segments_ = kept`、`tracked_*=...`、`base_index_ = new_base`、`SaveManifest`（`:600-603`）。
7. 注释明确设计意图：`base_index` 只能在归档/删除全部成功后再前移，否则会留下"日志段还在、base 已跳过"的假象（`:550-552`）。

### 2.4 `archive_dir` 归档路径的实现细节（A 级）

| 维度 | 现状 | 证据 |
|---|---|---|
| 粒度 | 整段 `wal-<start>.log`；**活动段永不归档**（要等 rotate 后才可能） | `wal_log.cpp:559-563` |
| 时机 | 只在 `TruncateBefore`（即快照触发 GC）时；没有独立定时归档 | 调用链 §2.2 |
| 目录 | 一个扁平目录 `archive_dir`；文件名沿用 `wal-<start>.log`；多节点归档到同一目录会重名/串数据（需运维按节点分目录） | `wal_log.cpp:573-574` |
| 幂等 | 目标存在即跳过（`exists` 检查，`wal_log.cpp:575`） | — |
| 完整性 | 无 CRC 复算、无大小校验、无临时文件 + rename；`std::filesystem::copy_file` 不是原子发布 | `wal_log.cpp:576`；对比 `snapshot_store.cpp:195-206` 有 fsync/rename |
| 持久性 | 复制后**没有 fsync 目标文件/目录**，就删除源段；掉电可能"源已删、归档未持久" | `wal_log.cpp:575-593` |
| 元数据 | 不复制/不生成 `CURRENT`、无归档 manifest、无节点 id/format 版本 | 全块 `:563-584` 只 copy 段文件 |
| 保留 | 归档目录**只增不减**，没有 retention/清理 | 全仓无删除归档目录的代码 |
| 读回 | 恢复路径从不读 `archive_dir`（`raft_node.cpp:333-447` 只用本地 `data_dir`）；`archive` 相关代码只在 config/wal_log/startup/builder/options 出现 | A 级 grep 结论 |
| 指标/日志 | 无归档计数；GC 成功日志只含 `base` 与 `segments`（`raft_node.cpp:323-325`） | — |
| 失败 | 归档失败 → `TruncateBefore` false → `CompactWal` 计 `persist_errors` + `wal_gc_fail` → base 不前进（安全），但快照调用方不知道 | `raft_node.cpp:314-318`；`snapshot_service.cpp:47-49` |

### 2.5 `--archive-dir` 的配置面：两个入口，只有一个是真接线

| 入口 | CLI flag | 配置文件 key | 是否真正生效 | 证据 |
|---|---|---|---|---|
| `bustub-replica`（SQL 产品路径） | ✅ `--archive-dir <dir>`（`options.h:41` 字段） | —（只有 CLI） | ✅ `ParseOptions` 解析（`options.cpp:126`）→ `MakeReplicaConfig` 写入 `config.archive_dir`（`options.cpp:174`）→ `BuildOwnedRuntime` 调 `wal_log->SetArchiveDir`（`replica_builder.cpp:346-348`） | A 级；`build/bin/bustub-replica.exe --help` 也列出该 flag |
| `replicationd`（daemon/部署路径） | ❌ 没有 `--archive-dir`（usage `replicationd.cpp:49-76`，arg 循环 `:118-188` 无此分支） | ✅ `archive_dir=<dir>` 可被 `LoadFromFile` 解析（`config.cpp:154-155`），`ValidateConfig` 会创建/探测目录（`startup.cpp:254-256`） | ❌ **从不调用 `SetArchiveDir`**：`replicationd.cpp` 全文 `archive` 命中 **0**；创建 `WalLog` 后只 `SetSegmentLimits/Open`（`replicationd.cpp:370-387`） | A 级 grep + 源码 |
| 嵌入式/库用户 | — | `ReplicaConfig.archive_dir` | 需自己 `wal_log.SetArchiveDir`（`wal_log.h:62`） | A 级 |

配套事实：
- **归档触发依赖快照**：`bustub-replica` 没有定时快照/定时归档（`snapshot_interval_ms` 只被 `replicationd` 使用，`replicationd.cpp:469-488`；`bustub-replica` 的唯一触发是 `kTakeSnapshot` RPC，`tcp_transport.cpp:1849-1861` / `raftctl --snapshot`，`raftctl.cpp:43,139-140,277-303`）。不触发快照就永远不 rotate/不归档。
- **段大小**：默认 64 MiB（`config.h:52-53`），决定"最多攒多久才归档"；`bustub-replica` **没有 `--segment-bytes` flag**（`options.cpp:113-126` 的取值型 flag 列表无此项），只能吃默认 64 MiB。
- **部署**：`deploy/systemd/config.example` 与 `deploy/k8s/statefulset.yaml:57-60` 都没有 `archive_dir`/归档参数；结合 `replicationd` 未接线，当前 systemd/K8s 部署**开不出 WAL 归档**。

### 2.6 失败语义与风险表

| 场景 | 行为 | 风险 |
|---|---|---|
| 归档目录不可创建/不可写 | `TruncateBefore` false；源段不删；base 不前进；`wal_gc_fail` + `persist_errors` | WAL 持续增长，无主动重试；快照方不知情 |
| copy 失败（磁盘满/权限） | 同上 | 同上 |
| 目标已存在（同名段） | 跳过复制，继续删源段 | 若历史归档文件损坏/截断，会被当作"已归档"永久保留错误内容 |
| 复制成功、删除前掉电 | 归档可能未持久（无 fsync） | PITR 归档缺口 |
| 归档成功但 base 未写 `CURRENT`（SaveManifest 失败） | 返回 false；代码顺序为"先删段/改 `segments_`/改内存 `base_index_`，最后 `SaveManifest`"，失败时磁盘 `CURRENT` 仍是旧值而内存 base 已前移 | 下次 `Open` 会从旧 `CURRENT`（较小 base）恢复，`ScanDirectory` 以实际文件为准，通常仍自洽（旧 base 更保守）；但调用方看到失败 |
| 活动段未 rotate | 该段内 <= index 的记录无法归档/删除 | 归档路径永远滞后至少一个段（最多 64 MiB） |

### 2.7 与 Phase 6 的关系

- **可直接复用**：`WalLog::SetArchiveDir` 的调用点（`wal_log.h:62` + `wal_log.cpp:563-584`）、`TruncateBefore` 的"失败不删段/不推进 base"语义、段命名与 `CURRENT` 格式、`WalWriter` 的串行化（`wal_writer.cpp:265-269`）、`WalStorage::TruncateBefore` 虚接口（可用装饰器接管归档）。
- **必须新增**：归档 sink 抽象（本地/对象存储）、归档完整性校验与 fsync/原子发布、归档 manifest/元数据、归档保留与重试、归档指标、恢复端从归档拉取并组装 `data_dir`（含"归档段 + 活动段尾部"的合并）。

---

## 3. `sync_archive_object_store.sh` 的实际行为

文件：`scripts/linux/sync_archive_object_store.sh`（28 行，A 级全文已读）。

### 3.1 脚本接口

- `set -euo pipefail`（`:6`）。
- 仅接受两个参数：`--source DIR` / `--target <rclone-remote:path|s3://bucket/prefix|local-dir>`（`:9-19`）；未知参数 → `exit 2`；缺参 → usage + `exit 2`。
- 参数解析用裸 `$2`：`--source` 放最后（缺值）时 `set -u` 触发 unbound variable → **exit 1**（实测），与"参数错误 = 2"不一致。
- 没有任何 scheme/URI 校验、没有 `--dry-run`、没有重试、没有并发锁、没有归档 manifest、没有校验和验证（除 rclone `--checksum`）、没有环境变量约定（AK/SK 完全靠 CLI 自身配置）。

### 3.2 分支选择顺序（这是最容易踩的坑）

```text
1) command -v rclone 存在  → exec rclone sync "$SRC" "$TARGET" --checksum --create-empty-src-dirs   (:20-21)
2) 否则 TARGET 以 s3:// 开头且 command -v aws 存在 → exec aws s3 sync "$SRC" "$TARGET" --delete   (:23-24)
3) 否则本地镜像：mkdir -p "$TARGET"; exec rsync -a --delete "$SRC"/ "$TARGET"/                  (:26-28)
```

**分支 1 优先于分支 2**：只要机器装了 rclone，即使 target 写成 `s3://bucket/prefix` 也走 rclone；而 rclone 的 remote 语法是 `remote:path`，`s3://...` 不是合法 rclone remote（会被当作名为 `s3` 的 remote，报"didn't find section in config file"）→ **rclone 已安装时，aws 分支永远不可达**。这是"aws 分支存在但实际不可用"的典型陷阱。

### 3.3 各分支行为与失败语义

| 分支 | 真实命令 | 删除语义 | 失败语义 |
|---|---|---|---|
| rclone | `rclone sync SRC TARGET --checksum --create-empty-src-dirs` | `sync` = 让 destination 与 source 完全一致（会删除目标侧多余对象） | `exec` 替换 shell，**退出码 = rclone 退出码**；无重试；部分传输可能留下半套目标 |
| aws | `aws s3 sync SRC TARGET --delete` | 显式 `--delete`（删除目标侧多余对象） | 同上，退出码 = aws；`--source` 目录不存在等由 aws 报错 |
| 本地 | `mkdir -p TARGET; rsync -a --delete SRC/ TARGET/` | `--delete`（镜像） | `exec` 替换 shell；**依赖 rsync**（本机缺失 → 目标目录已建、随后 `exec: rsync: not found`，exit 127，实测）；源不存在 → rsync 退出非 0 |
| 目标 scheme 不认识（如 `oss://`、`gs://`） | 走到本地分支，把 URL 当目录名 `mkdir -p 'oss://bucket/prefix'` | — | Linux 上会**静默建出名为 `oss:` 的本地目录**（冒号合法）→ "同步成功但同步到了本地"；Windows 上 `mkdir` 报 `Invalid argument`，exit 1（实测） |

### 3.4 本次实测（C 级，详见附录 A）

本机（Windows/MSYS）`rclone`、`aws`、`rsync` **均不存在**，因此远程分支未实测（环境限制）；本地分支实测：

| 用例 | 结果 |
|---|---|
| `--source <tmp>/src --target <tmp>/dst` | 先创建 `dst`，随后 `exec: rsync: not found`，**exit 127** |
| `--target oss://bucket/prefix` | 落到本地分支，`mkdir: cannot create directory ...: Invalid argument`，exit 1（Windows；Linux 会静默建本地目录） |
| 未知参数 `--bogus` | exit 2 |
| 缺值 `--source`（末尾） | exit 1（unbound variable，非 2） |

### 3.5 设计缺口清单

1. **没有对象存储抽象**：它只是"把目录交给外部 CLI"，没有 Put/Get/List/Stat、没有对象 key 规划、没有分块上传、没有校验回读。
2. **没有协议/部署契约**：`remote:` / `s3://` / 本地目录三种语义混在一起，且 rclone 优先级导致 aws 不可达（§3.2）。
3. **破坏性**：rclone/aws/rsync 都会删除目标侧多余文件（`sync`/`--delete`）；对"多个节点共用一个 bucket 前缀"或"本地已有更完整归档"的场景有误删风险。
4. **不是原子的**：源目录是活跃目录（WAL 正在 append、快照正在写 `take-*.bin`/`snap-*.tmp`、归档复制未 fsync），sync 可能复制到半截文件；脚本没有排除规则（例如 `*.tmp`、`CURRENT`、`take-*.bin`）。
5. **依赖隐式环境**：rclone/aws/rsync 任一缺失都会改变语义（甚至 127 失败）；凭据/endpoint/region 完全在 CLI 侧，仓库无文档/校验。
6. **无测试/无 CI/无部署接线**：全仓只有文档引用（`docs/整合/16_Phase1-4修改文件清单.md:325`、`面试资料/10_归档/docs_interview_历史题库/Step2-3-新增面试问题.md:221-227`），`scripts/linux/ci.sh:32` 的 46 个 target 与 `:99` 的在线备份步骤都不跑它。
7. **没有失败可见性**：脚本自身不写成功/失败标记，调用方只能看退出码；乱序/并发运行会互相覆盖。

### 3.6 结论

`sync_archive_object_store.sh` **可以保留为运维逃生脚本/过渡方案**，但：
- 不能作为 Phase 6 的 `ObjectStore` 实现；
- 其中 "aws 分支"在 rclone 存在时不可达，必须改成分支策略（按 target scheme 显式选择，或要求 `--backend rclone|aws|local`）；
- Phase 6 的内置上传/下载必须替代它，或至少让内置实现与它共用同一套 key 布局/manifest。

---

## 4. `pitr_restore.sh` / `pitr_truncate_wal.py` 的流程与依赖

文件：
- `scripts/linux/pitr_restore.sh`（48 行）
- `scripts/linux/pitr_truncate_wal.py`（91 行）

### 4.1 输入/输出约定

| 参数/产物 | 约定 | 证据 |
|---|---|---|
| `--snapshot-archive DIR` | DIR 下直接放 `snap-<N>/{MANIFEST,state.bin}`（与 `backup_snapshot.sh` 的备份目录布局一致） | `pitr_restore.sh:14,28-34`；`backup_snapshot.sh:83` |
| `--wal-archive DIR` | DIR 下放 `wal-*.log`（`WalLog` 段文件，`WLS1` 段头） | `pitr_truncate_wal.py:39-48` |
| `--target-index N` | 目标逻辑下标（含） | `pitr_restore.sh:16` |
| `--output-dir DIR` | 生成 `DIR/snap/`（快照）+ `DIR/raft/`（截断 WAL + `CURRENT`）+ `DIR/PITR_INFO` | `pitr_restore.sh:26,39-46` |
| `PITR_INFO` | `snapshot_index=<best>` / `target_index=<N>` / `restore_mode=snapshot+truncated_wal` | `pitr_restore.sh:42-46` |
| 启动提示 | `bustub-replica --db $OUT/bustub.db --raft-data $OUT/raft --snapshot-dir $OUT/snap ...` | `pitr_restore.sh:48` |

注意：仓库里**没有自动生产 `snap-*` 快照归档的组件**。`WalLog` 只归档 WAL 段；快照侧的"归档目录"要么手工把 `backup_snapshot.sh` 的备份目录拼起来，要么手工 `cp`。`backup_snapshot.sh` 一次只备份"触发时刻的一代"，并不持续累积历史代。

### 4.2 `pitr_restore.sh` 流程（逐行）

| 步骤 | 行号 | 行为 |
|---|---|---|
| 1 | `:7` | `set -euo pipefail` |
| 2 | `:12-24` | 解析四个必填参数；未知参数 exit 2；缺参 usage exit 2 |
| 3 | `:25` | `ROOT="$(cd "$(dirname "$0")/../.." && pwd)"` 定位仓库根 |
| 4 | `:26` | `mkdir -p "$OUT/snap" "$OUT/raft"`（失败即退出） |
| 5 | `:27-34` | 遍历 `$SNAPSHOT_ARCHIVE/snap-*`，取 `n <= TARGET` 的**最大 n**；非目录/非数字跳过 |
| 6 | `:35-38` | 没有可用快照 → `exit 1` |
| 7 | `:39` | `cp -a "$SNAPSHOT_ARCHIVE/snap-$best/." "$OUT/snap/"` —— **把世代目录的内容摊平到 `$OUT/snap/`** |
| 8 | `:40-41` | `python3 pitr_truncate_wal.py --archive $WAL_ARCHIVE --target $TARGET --snapshot-index $best --out "$OUT/raft"` |
| 9 | `:42-46` | 写 `PITR_INFO` |
| 10 | `:47-48` | 打印恢复路径与启动命令 |

### 4.3 `pitr_truncate_wal.py` 流程

| 步骤 | 行号 | 行为 |
|---|---|---|
| 1 | `:16-17` | `SEG_HEADER=20`、`REC_HEADER=24` |
| 2 | `:32-34` | `target < snapshot_index` → 打印错误、返回 1 |
| 3 | `:39-48` | `glob("wal-*.log")` 按 `start_index` 数值排序；读段头；**`data[:4] != b"WALR"` 判错退出**（`:44`）；`start = u32(data, 8)`（`:47`） |
| 4 | `:50-79` | 遍历段：`start > target` 即停；段内从 offset=20 逐条解析 24 B 记录头（`payload_len = u32(offset+20)`，`:61`）；记录 index = `start + j`；`index > target` 时置 `reached` 并跳出；否则累积原始记录；把 `段头 + 记录前缀` 写到 `out/name`；`if reached: break` |
| 5 | `:77-79` | 没有任何记录被复制 → `no WAL records <= target`，返回 1 |
| 6 | `:81-85` | 写 `out/CURRENT`：`version=1`、`base_index=<snapshot_index>`、每段一行 `segment=<start>:<绝对路径>`；打印 `copied N segments...` |

### 4.4 依赖与假设

| 依赖/假设 | 现状 | 风险 |
|---|---|---|
| bash + GNU coreutils `cp` | 依赖 | 跨平台（Windows 需 MSYS/WSL） |
| `python3`（标准库 `argparse/pathlib/struct`） | 依赖；不依赖 zlib | 目标机可能无 python3 |
| 快照归档布局为 `snap-<N>/...` | 假设 | 但脚本自己**摊平**了（§4.6 P0-2） |
| WAL 段头 magic = `WALR` | **错误假设**（真实是 `WLS1`） | 真实归档必失败（§4.6 P0-1） |
| WAL 段按 `wal-<N>.log` 命名、start 在 header offset 8 | 与 `WalLog` 一致 | — |
| 记录 CRC / 段头 CRC | **不校验**（脚本忽略 header 最后 4 B 与每条记录尾部 4 B CRC） | 坏归档静默通过 |
| 段连续性 | **不校验** gap（面试文档也承认：`docs/interview/Step2-3-新增面试问题.md:210`） | 可静默少恢复 |
| `hard_state`（term/votedFor） | **不恢复、不生成** | term 回退（§4.6 P0-3） |
| 状态机类型/格式（`log`/`kv`/`sql`） | 不记录在 `PITR_INFO` | 用错 `--state-machine` 会按错误语义 apply |
| 源集群 term/协议版本 | 不记录 | 跨版本恢复无据可依 |
| 快照 MANIFEST 的 `last_term` | 未用于恢复 hard_state | 同上 |

### 4.5 本次实测（C 级，附录 A）

用仓库内真实产物构造最小归档：
- 快照归档 = `artifacts/backup-verify/backup/snap-12/`（MANIFEST: `last_index=12,last_term=3`）
- WAL 归档 = `artifacts/backup-verify/node0/wal/wal-000000001.log`（实测 442 B，段头 `WLS1`，start=1，共 13 条记录，最后一条 `index=13, term=3`）
- target = 12

| 用例 | 结果 |
|---|---|
| 原脚本（仓库版本） | **exit 1**，stderr：`bad segment magic: ...\wal-000000001.log`；但 `$OUT/snap/{MANIFEST,state.bin}` 已经被摊平复制出来（部分产物残留） |
| 打补丁的**临时副本**（仅把段头校验改成 `WLS1`，仓库脚本未改） | `copied 1 segments, target=12, base=12`，产出 `raft/{CURRENT,wal-000000001.log}` |
| 用摊平布局启动 `replicationd`（`--snapshot-dir $OUT/snap --data-dir $OUT/raft --state-machine kv`） | **exit 1**：`replicationd: recover failed: snapshot is older than the compacted wal (snapshot=0, wal=12)`（`raft_node.cpp:418-424` 的检查） |
| 同一 WAL，快照改成正确布局 `snap-12/{MANIFEST,state.bin}` | **exit 0**：`listening ... log=12 term=0`，随后 idle 正常退出 |

> 说明：恢复探针使用仓库内 Windows 构建 `build/bin/replicationd.exe`（2026-11-27 20:19）。该二进制早于 Phase 5 末次配置改动（不含 `object_store_uri` key），因此**只用于验证 recovery/layout 行为**，不用于配置结论；涉及 daemon 配置的结论以源码为准（§5）。打补丁的 python 副本只存在于 `%TEMP%`，仓库脚本未修改。

### 4.6 缺陷清单（按严重度）

| 编号 | 级别 | 缺陷 | 证据 | 影响 |
|---|---|---|---|---|
| P0-1 | **Blocker** | 段头 magic 校验写成 `WALR`，真实段头是 `WLS1` | `pitr_truncate_wal.py:44`；`wal_log.cpp:32`；实测 §4.5 | 对真实 WAL 归档**必然失败**（"PITR 可用"不成立） |
| P0-2 | **Blocker** | 快照被摊平复制：`cp snap-N/. → OUT/snap/`，而 `SnapshotStore` 只认 `snap-<N>/` 子目录 | `pitr_restore.sh:39`；`snapshot_store.cpp:106-134`；实测 §4.5 | 恢复时 `LatestIndex==0` → 触发 "snapshot older than compacted wal" → **启动失败** |
| P0-3 | **High** | 不恢复 `hard_state`：恢复节点 `currentTerm=0`，而快照/日志最后 term=3；`StartElection` 不校验 `currentTerm >= lastLogTerm` | 实测 `log=12 term=0`；`hard_state.h:40-44`（文件不存在 = 全新节点 term=0）；`raft_node.cpp:984-1004`（直接 `CurrentTerm()+1`） | term 回退，违 Raft 不变量；多节点/后续快照存在安全性风险 |
| P1-1 | **High** | 不校验"最后复制到的 index == target"；归档若在 target 之前结束，脚本成功返回但只恢复到更早的点 | `pitr_truncate_wal.py:50-79`（无该断言） | 静默少恢复（PITR 精确性被破坏） |
| P1-2 | **Medium** | target == snapshot_index 时仍要求至少 1 条 WAL 记录（`copied` 非空），否则返回 1；纯快照恢复本应合法 | `pitr_truncate_wal.py:77-79` | "恢复到快照点"这一最基本用例失败 |
| P1-3 | **Medium** | 不校验段头 CRC / 记录 CRC / 段连续性 | `pitr_truncate_wal.py:39-79`（只读 magic/index/len）；面试文档自认 gap：`docs/interview/Step2-3-新增面试问题.md:210` | 坏归档静默产生坏恢复 |
| P1-4 | **Medium** | 没有快照归档的生产者/retention：快照只存在本地 2 代；`replicationd` 不归档 WAL；`bustub-replica` 仅 RPC 触发 | §1.6、§2.5 | PITR 的"连续归档链"事实上不存在 |
| P1-5 | **Medium** | 快照复制前不校验 MANIFEST/CRC；Python 失败时已留下部分输出（实测 `OUT/snap` 残留） | `pitr_restore.sh:39`（先 cp 后调用 python） | 输出目录可能半成品，误启动 |
| P2-1 | Low | `--target-index` 未校验数字/正数；`(( n <= TARGET ))` 对非数字按变量名/0 处理 | `pitr_restore.sh:16,32` | 报错误导（"no snapshot"） |
| P2-2 | Low | `PITR_INFO` 缺 `state_machine`/format/protocol/term；启动命令未带 `--hard-state` | `pitr_restore.sh:42-48` | 恢复语义不可审计、易配错状态机 |
| P2-3 | Low | 假设单节点归档目录；多节点归档混在一起会取错段 | `pitr_truncate_wal.py:39-48` | 生产误用 |
| P2-4 | Low | 已进入快照的旧记录仍被复制（`index <= target` 而非 `> snapshot`） | `pitr_truncate_wal.py:50-79` | 冗余（重放会跳过，不算错） |

> **最终修复状态（2026-11-28 Phase 6 实施后）**：P0-1/P0-2/P0-3、P1-1/P1-3 已修；P1-2 未采用（有意保持
> `target > snapshot`）；P1-4/P1-5 部分；P2-1/P2-2/P2-4 已修、P2-3 仍开放。逐条证据见 §0.0.2 与
> [`28_Phase6完成报告.md`](28_Phase6完成报告.md) §6。

### 4.7 结论

- 当前的 `pitr_restore.sh`/`pitr_truncate_wal.py` **不能作为"PITR 已实现"的证据**：真实格式下 P0-1 直接失败；修掉后 P0-2 仍导致恢复不可启动；再修好后 P0-3 仍有 term 回退风险。
- 面试/文档中的既有口径需要下调或加限定：`docs/interview/Step2-3-新增面试问题.md:201-217` 把 PITR 描述为"已做、只缺演练"，与本次实测不符；`docs/整合/11_Phase1-6检查与剩余问题.md:265-266` 的"无真实集群 PITR 端到端演练"更接近事实。
- **与并行计划的口径差异（重要）**：`docs/整合/25_Phase6实施计划.md` 的 S6 验收（截至盘点时点 `:1021`）写"`pitr_truncate_wal.py` 修后本地 PITR PASS"；按本文 §4.5 实测，只修段头 magic 仍会因 **P0-2（快照摊平）** 启动失败，且 **P0-3（hard_state/term）** 未修时恢复语义不安全。建议计划把 P0-2/P0-3 纳入 S6 验收，否则"本地模式 PASS"无法成立。
- **最小可交付修复（脚本级，不含对象存储）**：P0-1、P0-2、P0-3 + P1-1；再加"target==snapshot 允许""校验 CRC/连续性""失败清理输出目录"。**Phase 6 应优先做成 C++ 工具/库**（复用 `WalRecord` 解析与 `SnapshotStore` 布局，天然避免 python 与 C++ 格式漂移）。

> **最终状态（2026-11-28 实施后）**：P0-1/P0-2/P0-3 与 P1-1/P1-3 已修（见 §0.0.2）；但**没有做成 C++ 工具**——
> 最终以 Python 工具链（`pitr_test.py` 15 例 e2e）交付，对象存储→本地由 C++ `ReplicaArchiveService::FetchSnapshot/FetchWal`
> 提供（无 CLI）；PITR 仍只支持 `--target-index`，`target==snapshot` 仍拒绝。P2 "优先 C++" 的建议**未采纳**，
> Python/C++ 双实现漂移风险登记为残余风险（R-P6-05）。

---

## 5. 现有配置中 `object_store_uri` 等字段的占位/校验

### 5.1 `ReplicaConfig` 的 27 个字段与 Phase 6 预留

`ReplicaConfig` 定义在 `src/include/replication/config.h:32-91`（93 行头文件），共 27 字段（14 旧 + 13 Phase 5 新增），字段只能**追加**、不能重排（注释 `:26-30`）。Phase 6 相关：

| 字段 | 声明 | 默认 | 用途/现状 |
|---|---|---|---|
| `snapshot_dir` | `config.h:57` | `""` | v2 世代快照目录（`SnapshotStore`） |
| `snapshot_path` | `config.h:55` | `""` | v1 单文件快照（历史） |
| `data_dir` | `config.h:51` | `""` | 分段 WAL 目录（`WalLog`） |
| `wal_segment_bytes` | `config.h:53` | 64 MiB | 段大小（只影响 archive 粒度/rotate） |
| `archive_dir` | `config.h:58-59` | `""` | WAL 归档目录（Phase 5 新增） |
| `object_store_uri` | `config.h:86-87` | `""` | **Phase 6 预留：Phase 5 非空即拒绝** |

### 5.2 `object_store_uri` 全链路

| 环节 | 现状 | 证据 |
|---|---|---|
| 结构字段 | `std::string object_store_uri;`，位于 `// ── Phase 6 预留：Phase 5 非空即拒绝，禁止静默忽略 ──` 段 | `config.h:86-87` |
| 配置文件解析 | `object_store_uri = value`（`--config` key=value 格式） | `config.cpp:185-186` |
| 校验 | 非空 → **error**：`"object_store_uri is reserved for Phase 6"` | `startup.cpp:269-272`；`startup.h:45` |
| URI 语法/格式校验 | **无**（因为非空就整体拒绝，还没到解析 scheme 的一步） | 同上 |
| 运行时使用 | **无**（`grep object_store` 在 `src/replication/*.cpp` 只命中 config 解析与校验两处） | A 级 |
| `bustub-replica` CLI | **没有** `--object-store-uri` flag（`options.h:30-49`、`options.cpp:113-126` 均无） | A 级 |
| `replicationd` CLI | **没有** flag；配置文件可解析（`LoadFromFile`）但随后被 `ValidateConfig` 拒绝 | `replicationd.cpp:83-91`（加载 config）+ `:277-300`（校验） |
| 测试 | 默认值空（`replica_config_test.cpp:117`）；解析非空（`:195,212`）；拒绝（`:453-460`）；`startup_test.cpp:183-187`；`replica_builder_test.cpp:350-352` | B 级 |
| 静态门禁 | `scripts/phase5/verify_phase5.py:191` 只检查字段名存在 | A 级 |
| 文档计划 | "非空即 error；P6 再实现" | `docs/整合/22_Phase5实施计划.md:499`；`docs/整合/24_Phase5完成报告.md:236-237` |

**结论**：`object_store_uri` 现在只是"占位 + fail-fast"，既没有 URI 语义（`local://`、`s3://`、`file://`？），也没有凭据/endpoint/region/retention 等配套字段，Phase 6 必须把它从"拒绝"改成"解析 → 选 backend → 校验/建连"，并且**保留**：不认识的 scheme 必须显式失败（不能静默退化成本地目录）。

### 5.3 `archive_dir` 全链路

| 环节 | 现状 | 证据 |
|---|---|---|
| 结构 | `std::string archive_dir;`（Phase 5 新增） | `config.h:58-59` |
| 解析 | `archive_dir = value` | `config.cpp:154-155` |
| 校验 | 非空时 `CheckDirectory`（`ProbeWritableDirectory`：create_directories + 写探针 + 删） | `startup.cpp:33-38,102-136,254-256` |
| `bustub-replica` CLI | ✅ `--archive-dir` | `options.h:41`；`options.cpp:126,174,234` |
| `replicationd` CLI | ❌ 无 | `replicationd.cpp:49-76,118-188` |
| `replicationd` 运行时接线 | ❌ 无（config 可以解析，但创建 `WalLog` 后不调 `SetArchiveDir`） | `replicationd.cpp:370-387`；全文 `archive` 命中 0 |
| 生产装配（Builder） | ✅ `wal_log->SetArchiveDir(config.archive_dir)` | `replica_builder.cpp:346-348` |
| 测试 | 配置解析/默认值（`replica_config_test.cpp:110,184-205`）；校验会创建目录（`startup_test.cpp:127-140`）；**行为/内容/失败语义 0 测试** | B 级 |
| 部署配置 | systemd/K8s 均未设置；`replicationd` 也未接线 | `deploy/systemd/config.example`；`deploy/k8s/statefulset.yaml:57-60` |

### 5.4 两个工具/入口的字段暴露矩阵（与归档/PITR 相关）

| 字段 | `ReplicaConfig` | `bustub-replica` CLI | `replicationd` CLI | `replicationd` 配置文件 | 实际消费者 |
|---|---|---|---|---|---|
| `object_store_uri` | ✅（预留） | ❌ | ❌ | ✅ 解析（随后拒绝） | ❌ 无 |
| `archive_dir` | ✅ | ✅ `--archive-dir` | ❌ | ✅ 解析+校验 | ✅ 仅 `bustub-replica`（Builder） |
| `snapshot_dir` | ✅ | ✅ `--snapshot-dir` | ✅ `--snapshot-dir` | ✅ | ✅ 两个入口 |
| `data_dir` | ✅ | ✅ `--raft-data` | ✅ `--data-dir` | ✅ | ✅ 两个入口 |
| `wal_segment_bytes` | ✅ | ❌ 无 flag（只有默认 64 MiB） | ✅ `--segment-bytes` | ✅ | ✅ 两个入口 |
| `snapshot_interval_ms` | ✅ | ❌（`bustub-replica` 不启用定时快照） | ✅ `--snapshot-interval-ms` | ✅ | ✅ 仅 `replicationd` |
| `snapshot_chunk_budget` | ✅ | ❌ | ❌ | ✅ 解析（但 `replicationd` 未使用，0 命中） | ✅ 仅 `bustub-replica` Builder（`replica_builder.cpp:405`） |
| `hard_state_path` | ✅ | ✅ `--hard-state` | ✅ `--hard-state` | ✅ | ✅ 两个入口 |
| `db_path` | ✅ | ✅ `--db` | ❌（kv/log 模式） | ✅ | ✅ SQL 模式 |

### 5.5 `ValidateConfig` 的行为（Phase 6 的校验插入点）

- 唯一校验入口：`startup.cpp:138-275`；`ConfigCheck{errors,warnings}`（`startup.h:33-38`）；`FormatConfigCheck` 渲染（`startup.cpp:277-286`）。
- **有副作用**：目录类校验会 `create_directories` + 写 `.write_probe` + 删（`startup.cpp:102-136`）；`--check-config` 与 Builder 都会创建目录（`startup.h:40-46` 已声明）。
- 调用点：`ReplicaBuilder::Build/BuildOwnedRuntime`（`replica_builder.cpp:311,137,190`）、`replicationd --check-config`（`replicationd.cpp:291-300`）、`bustub-replica --check-config`（`options.cpp:191-205`）。
- 与 Phase 6 相关规则：`archive_dir` 可写（`:254-256`）、`object_store_uri` 非空 error（`:269-272`）；**没有** URI scheme/凭据/远端可达性/retention 的校验。

> **Phase 6 最终实现（回填）**：`object_store_uri` 已从"非空即 error"改为"**格式校验 + 合法即启用**"（`ParseObjectStoreUri`，
> 不探测目录/不做网络 IO）；新增第 28 字段 `archive_prefix`（`ValidateObjectKey` 校验，无 URI 时 warning）；
> 目录类校验的 `create_directories` 副作用保持不变；`s3://` 语法合法，但真正失败在 Builder
> （`ReplicaBuildFailure::kObjectStore`，fail-fast）。见 [`28_Phase6完成报告.md`](28_Phase6完成报告.md) §7.1。

### 5.6 部署侧配置现状

- systemd：`deploy/systemd/config.example` 里只有 `data_dir/snapshot_dir/hard_state/state_machine/wal_segment_bytes/snapshot_interval_ms/metrics_port`，**没有 archive/object store**。
- K8s：`deploy/k8s/statefulset.yaml:57-60` 只传 `--data-dir/--snapshot-dir/--hard-state/--state-machine/--snapshot-interval-ms`，同样没有归档参数。
- 冷备文档：`deploy/README.md:63-85` 的"停止进程 → cp wal + snapshot + hard_state → 用备份目录启动"是**当前唯一被文档化的可恢复备份流程**（含 hard_state），与在线 PITR 脚本形成对比（PITR 脚本没有 hard_state）。

---

## 6. 是否已有 ObjectStore 抽象/文件

### 6.1 代码检索结论（A 级）

| 检索 | 结果 |
|---|---|
| `src/` 下文件名含 `object/store/backend/archive` | 仅 `snapshot_store.h/.cpp`、`log_store.h`、`primer/trie_store.*`；**没有** `object_store.*`、`local_object_store.*`、`object_store_snapshot_backend.*` |
| `grep -rn "ObjectStore" src tools test` | **0 命中** |
| `grep -rn "object_store_uri" src tools test` | 仅 `config.h:87`、`config.cpp:185-186`、`startup.cpp:270-271`、`startup.h:45` + 测试；**没有运行时消费者** |
| 网络/SDK 依赖 | `CMakeLists.txt`/`src/**/CMakeLists.txt` 无 `curl`/`aws`/`s3`/`openssl` 的 find_package/link；仓库没有对象存储 SDK 依赖 |
| 进程内 HTTP 能力 | 只有 `http_server.h/.cpp`（服务端 metrics/healthz/readyz，`src/replication/http_server.cpp`），不是 HTTP client，不可用于 S3 REST |

### 6.2 文档中的 Phase 6 计划

| 文档 | 内容 |
|---|---|
| `docs/整合/10_PortsAdapters具体改造方案.md:231-248` | `ObjectStore` 接口草图（`PutFile(local,key,error)` / `GetFile(key,local,error)`）；实现：`LocalObjectStore`（本地 content-addressed 目录）、`S3ObjectStore`（需 SDK/凭据，没有就明确不支持）、`RcloneObjectStore`（调外部 CLI，过渡方案） |
| 同文件 `:666-670`、`:750-752` | 计划新增文件：`src/include/replication/object_store.h`、`local_object_store.{h,cpp}`、`object_store_snapshot_backend.{h,cpp}` |
| 同文件 `:228` | `ObjectStoreSnapshotBackend`（S3/OSS/local） |
| `docs/整合/09_系统总体框架与设计模式改造分析.md:280,393-403` | Strategy 视角的 `ObjectStore`（`LocalObjectStore`/`S3ObjectStore`）与 `SnapshotService` 依赖注入设想 |
| `docs/整合/11_Phase1-6检查与剩余问题.md:218-236` | **状态：未开始**；缺口：Port、Local、ObjectStoreSnapshotBackend、PITR 从对象存储拉取、端到端恢复验证 |
| `docs/整合/22_Phase5实施计划.md:261,499,1056` | Phase 5 的 OUT 项；`object_store_uri` 预留；计划测试名 `RejectsObjectStoreUriUntilPhase6` |
| `docs/整合/24_Phase5完成报告.md:236-237,394` | `object_store_uri` 非空即拒绝；`replicationd` 未迁移列为 Phase 6 项 |

### 6.3 现有的"近似物"（都不构成抽象）

| 近似物 | 能做什么 | 缺什么 |
|---|---|---|
| `sync_archive_object_store.sh` | 把本地目录整体镜像到 rclone/aws/本地 | 无接口/无 key 规划/无校验/无重试/分支有坑（§3） |
| `SnapshotStore` | 本地世代目录的保存/加载/GC | 无远端 backend、无 list、无上传/下载 |
| `WalLog::SetArchiveDir` | GC 前复制段到本地目录 | 仅本地 copy、无 fsync/manifest/读回 |
| `backup_snapshot.sh` + `restore_snapshot.sh` | 在线备份一代快照 + CRC 校验 + 恢复（本地） | 只覆盖快照点、RPO=触发时刻、无 WAL 链、无远端 |
| `backup_sql_snapshot.sh` | SQL 快照目录按时间戳归档 + retain（本地） | 布局假设与 v2 目录不一致（脚本第 31 行假设 `$SNAP/MANIFEST` 直接在顶层）；无测试 |
| `raftctl --snapshot` | 触发 leader 立即打快照（备份触发器） | 只触发，不上传/不归档 |
| `deploy/README.md` 冷备 | 停进程 cp 三件套（含 hard_state） | 非在线、无对象存储 |

### 6.4 差距矩阵（Phase 6 目标能力 vs 现状）

| 能力 | 现状 | Phase 6 需要 |
|---|---|---|
| `ObjectStore` Port（Put/Get/List/Stat/Delete） | ❌ | 新增接口 + 错误语义 |
| `LocalObjectStore` | ❌（只有脚本级 rsync） | 新增 C++ 实现，供测试/无云环境 |
| S3/OSS Adapter | ❌（无 SDK/凭据） | 有 SDK 时实现；无 SDK 时**显式 unsupported** |
| 快照上传（按代） | ❌ | 保存成功后上传 + 上传 manifest + 幂等 key |
| 快照远端列出/下载 | ❌ | `List/Get` + 校验 + 导入为本地世代 |
| WAL 段上传（归档 sink） | ❌（只有本地 copy） | 与 `TruncateBefore` 集成的 sink |
| 上传失败语义 | ❌ | 失败不删本地/不推进 base；可重试、可观测 |
| 归档 manifest/元数据 | ❌ | 记录 format/state_machine/index/term/CRC/时间 |
| 归档 retention | ❌ | 本地 vs 远端分离策略 |
| PITR 端到端 | ❌（脚本不可用） | 修复/重写 + 从对象存储拉取 + hard_state + 校验 |
| 指标/告警 | ❌ | 上传/下载/失败/延迟/落后量 |
| 配置/校验 | 占位 fail-fast | URI/scheme/凭据/retention 校验 |
| 测试 | 0 | 单测 + 端到端 + CI |

### 6.5 结论

**没有任何 `ObjectStore` 抽象或实现文件**；Phase 6 是"从 0 新建"，脚本只能作为过渡/逃生手段。文档里已有接口草图和文件清单，可以直接作为设计起点（但建议把 `PutFile/GetFile` 扩展为 `Put/Get/List/Stat/Delete` + 明确的错误码/重试语义）。

> **最终状态（2026-11-28 回填）**：已按本建议新建 `ObjectStore` Port（`Put/PutFile/Get/GetFile/Exists/List/Delete` +
> 错误四分类 + URI/key 纯函数）与 `LocalObjectStore`；`sync_archive_object_store.sh` 保留为 deprecated 过渡；
> **S3 仍只是编译期占位**（见 §0.0.3、doc27）。

---

## 7. 测试缺口

### 7.1 现有覆盖（B 级）

| 测试文件（target） | 覆盖点 | 与 Phase 6 的关系 |
|---|---|---|
| `test/recovery/snapshot_state_test.cpp`（422 行，10 例） | `SaveAndLoadRoundTrip`（`:144`）、`KeepsOnlyLatestGenerations`（`:166`，断言默认 2 代）、`RejectsCorruptState`（`:186`）、`RejectsMissingManifestAndIncompleteTmp`（`:207`）、`RejectsManifestIndexMismatch`（`:233`）、`V1SnapshotCanBeMigratedToV2Generation`（`:248`）、server 级快照+恢复 2 例（`:292,362`） | 快照格式/GC/恢复核心有覆盖；**无归档/远端/下载** |
| `test/recovery/wal_log_test.cpp`（530 行，15 例） | segment 轮转、恢复、`TruncateBeforeDeletesWholeSegments`（`:214`）、`SnapshotBaseIndexSkipsCompactedSegments`（`:360`）、`RecoveryRejectsSnapshotOlderThanCompactedWal`（`:385`）、`ServerCompactsWholeSegmentsAndExposesMetrics`（`:408`）、`RewindTo*` 等 | GC 语义有覆盖；**归档路径 0 覆盖**（`SetArchiveDir` 在 `test/` 下无引用） |
| `test/recovery/snapshot_test.cpp`（142 行） | v1 安装快照恢复新 follower（`:48`） | v1 兼容 |
| `test/recovery/chunked_snapshot_test.cpp`（545 行，9 例） | 分块安装、乱序、CRC、restore 失败不 publish、adopt 幂等、追赶后继续写、集群 leader→follower 快照 | 快照发布路径强覆盖 |
| `test/recovery/startup_test.cpp`（11 例） | `AcceptsPhase5NetworkFieldsAndCreatesArchiveDbDirs`（`:127`，只验证 archive 目录被创建）、`RejectsPhase5SqlAndPhase6ReservedFields`（`:164`，object_store_uri 拒绝） | **只验证配置层**；archive 行为未验证 |
| `test/replica/replica_config_test.cpp`（18 例） | 27 字段默认值/解析/别名/未知 key/校验；`RejectsObjectStoreUriUntilPhase6`（`:453`） | 配置层 |
| `test/replica/replica_builder_test.cpp`（17 例） | `object_store_uri` 导致 Build 失败（`:350-352`） | 装配层 |
| `scripts/linux/verify_backup.sh` + `ci.sh:99` | 3 节点在线快照备份 → 恢复单节点 → 校验快照点状态、备份后的写不可见 | **唯一端到端备份测试**（非 PITR） |

CI 现状：`scripts/linux/ci.sh:32` 的 `TARGETS` 共 46 个 target（含上述 7 个快照/WAL/配置测试）；`:99` 有 "online backup" 步骤；**没有** PITR、对象存储、sync 脚本的 CI 步骤（全仓 `ci.sh`/`verify_p*.sh` 中 `pitr` 命中 0）。

### 7.2 缺口表

| 编号 | 缺口 | 严重度 | 说明/建议 |
|---|---|---|---|
| T-01 | WAL 归档路径无单测 | **P0** | `SetArchiveDir` + `TruncateBefore` 的"归档成功才删段/base 前进""归档失败不删段/base 不动""目标已存在幂等""归档内容与源段逐字节一致"均无测试；建议新增 `wal_archive_test.cpp` |
| T-02 | 归档失败→GC 失败的传播/可观测性无测试 | P0 | 需验证 `persist_errors` 增加 + `wal_gc_fail` 事件 + base 不变（`raft_node.cpp:314-318`） |
| T-03 | 快照 GC 前归档钩子不存在，也无测试 | P0 | Phase 6 新增后需测"最多保留 N 代本地 + 远端 M 代" |
| T-04 | PITR 脚本 0 测试、0 CI | **P0** | 仓库没有针对真实 `WLS1` 段的测试；面试材料声称的"合成 WAL 测试（3 条记录 target=2 → 80 B）"**在仓库内找不到对应测试文件/CI 步骤**（`docs/interview/Step2-3-新增面试问题.md:229-237`）；该合成夹具若按 `WALR` 手工构造，会掩盖 P0-1（推断，D 级） |
| T-05 | 对象存储 0 测试 | **P0** | 没有 `ObjectStore`，需要 fake/local 适配器单测 + 上传失败/重试/校验 |
| T-06 | `sync_archive_object_store.sh` 0 测试 | P1 | 至少 shellcheck/参数/分支选择/本地镜像测试；CI 不跑 |
| T-07 | `replicationd` 归档接线缺失无测试 | P1 | 因为功能没做；实现后需"config archive_dir → 实际归档"测试 |
| T-08 | PITR/恢复的 hard_state/term 无测试 | P0 | 恢复后 `currentTerm >= max(snapshot.last_term, WAL last term)` 应有断言 |
| T-09 | `backup_sql_snapshot.sh` 布局假设错误且无测试 | P2 | 脚本第 31 行假设顶层 `MANIFEST`，与 v2 目录 `snap-N/MANIFEST` 不符 |
| T-10 | 多节点 PITR 演练缺失 | P1 | 与 `docs/整合/11_Phase1-6检查与剩余问题.md:265-266` 一致 |
| T-11 | 归档/PITR 的跨平台（Windows 路径/CRLF）无测试 | P2 | 脚本用 `cp/rsync/python3`，Windows 需 MSYS/WSL |
| T-12 | `object_store_uri` 的 URI/scheme/凭据校验无测试 | P1 | 现在是"非空即错"，Phase 6 改语义后需要新测试矩阵 |
| T-13 | 大快照/大归档的流式与内存占用无测试 | P2 | `SaveFromFile` 已有流式实现，但无大文件测试 |

### 7.3 最小 Phase 6 测试集（建议）

1. `object_store_test.cpp`：`LocalObjectStore` 的 Put/Get/List/Stat/Delete、乱序 key、坏 key、原子写；S3 未配置时"明确 unsupported"。
2. `snapshot_archive_test.cpp`：Save 后上传、GC 前上传、上传失败不删本地、重复上传幂等、下载后代与本地一致（MANIFEST/CRC）。
3. `wal_archive_test.cpp`：归档成功/失败/已存在/只归档整段/活动段保留、失败后 base 不前进、归档段逐字节一致、重试跳过已存在。
4. `pitr_restore_test.cpp`（C++ 工具）/脚本 e2e：真实 `WLS1` 段、target 落在段中/段尾/快照点、target<snapshot 拒绝、坏 CRC 拒绝、恢复后 term 正确、输出布局 `snap-<N>/` 正确。
5. `scripts/linux/verify_pitr.sh` 加入 CI（Linux）：3 节点 → 写 → 快照 → 继续写 → 归档 → PITR 恢复到 target → 查询校验。
6. `sync_archive_object_store.sh` 的参数/分支测试（至少本地镜像 + 未知 scheme 必须失败）。

---

## 8. Phase 6 可直接复用与必须新增的接口清单（file:line）

### 8.1 可直接复用（A/B 级）

| 编号 | 能力 | 现有符号/位置 | 复用方式 | 约束/注意 |
|---|---|---|---|---|
| R1 | 快照世代格式 + MANIFEST/CRC | `SnapshotStore`：`snapshot_store.h:23-38`；写 `snapshot_store.cpp:161-208`（Save）/`:337-431`（SaveFromFile）；读 `:212-301` | 上传端直接读 `snap-<N>/state.bin+MANIFEST`；下载端按同格式落盘后用 `SaveFromFile`/直接发布 | MANIFEST 版本=2；目录名必须=index |
| R2 | 原子发布（tmp→fsync→rename→fsync dir） | `snapshot_store.cpp:195-206`；`src/include/replication/file_util.h:24-27,54-55`（`SyncFile/SyncDirectory/WriteFileAtomic`） | `LocalObjectStore` 的写文件可直接复用 `WriteFileAtomic` | Windows rename 覆盖限制，已有重试封装 `snapshot_store.cpp:48-100` |
| R3 | 流式保存（不整份进内存） | `SnapshotStore::SaveFromFile`（`snapshot_store.h:53`；`snapshot_store.cpp:303-433`） | 下载/恢复后发布一代；大 SQL 快照上传前的本地落盘 | `last_index>0`；输入必须是文件路径 |
| R4 | 最新代查询/路径 | `LatestIndex/LatestStatePath/Directory`（`snapshot_store.h:56-67`；`snapshot_store.cpp:435-497`） | 上传前"当前最新代"判定；恢复时校验 | 没有 list；只最新一代 |
| R5 | 启动清理半截代 | `SnapshotStore::CleanupBroken`（`snapshot_store.h:73`；`snapshot_store.cpp:526-550`）；调用点 `replica_builder.cpp:352-353`、`replicationd.cpp:350-355` | 下载/恢复后清理 tmp | 只处理 `snap-*` 目录，不处理 `take-*.bin` |
| R6 | WAL 段命名/头/CURRENT 格式 | `wal_log.cpp:267-306`（CreateSegment/9 位补零）、`:286-291`（WLS1 头）、`:109-149`（CURRENT） | 对象 key 命名（`wal-<start>.log`）、恢复端组装 `data_dir` | 段头 magic `WLS1`；`CURRENT` 只依赖 `base_index` |
| R7 | WAL 归档挂点 | `WalLog::SetArchiveDir`（`wal_log.h:61-62`）、`TruncateBefore`（`wal_log.cpp:549-604`） | 在 copy 处替换/追加 object store 上传；或实现 `WalStorage` 装饰器（`wal_storage.h:54-62` 虚 `TruncateBefore`） | 必须保留"失败不删段/不推进 base" |
| R8 | WAL GC 错误传播 | `RaftNode::CompactWal`（`raft_node.cpp:309-327`）、`SnapshotService::TakeSnapshot` 的 compact 回调（`snapshot_service.cpp:43-50`）、`WalWriter::TruncateStorage`（`wal_writer.h:83`；`wal_writer.cpp:265-269`） | 把上传失败纳入同一错误路径 + 指标 | `SnapshotService` 目前忽略返回值，Phase 6 需改成可见（至少日志/指标/重试） |
| R9 | 配置结构 + 唯一校验入口 | `ReplicaConfig`（`config.h:32-91`）；`ValidateConfig`（`startup.cpp:138-275`，插入点 `:269-272`）、`ConfigCheck`（`startup.h:33-38`）、`ProbeWritableDirectory`（`startup.cpp:102-136`） | 新增 `object_store_*` 字段 + scheme/凭据/retention 校验 | 校验有目录副作用；不要破坏 27 字段兼容 |
| R10 | 装配点 / 生命周期所有权 | `ReplicaBuilder::BuildOwnedRuntime` B4（`replica_builder.cpp:308-357`，WAL `:345-348`、SnapshotStore `:352-353`）、`ReplicaOwnedRuntime::snapshot_store`（`replica_app.h:175`）、`ReplicaServer::SetSnapshotStore`（`tcp_transport.h:278`；`tcp_transport.cpp:1356-1365`） | 把 ObjectStore/uploader 作为 runtime 成员，按同一顺序构造/析构 | R-TH-07：组件必须晚于 server 析构；`SetSnapshotStore` 在 Start 后告警 |
| R11 | 状态机流式序列化接口 | `StateMachine::SerializeToFile/RestoreFromFile`（`state_machine.h:53-63`）、`StateMachineHost`（`state_machine_host.h:34-36`） | 快照上传源 / 下载后恢复 | 默认返回 false，需状态机实现（SQL 已实现 `sql_state_machine.cpp:679-748`） |
| R12 | 快照触发入口 | `TcpTransport::TakeSnapshot`（`tcp_transport.h:588`；`tcp_transport.cpp:2290`）、`ReplicaServer::TakeSnapshot`（`tcp_transport.h:283`；`tcp_transport.cpp:1378`）、`kTakeSnapshot` RPC（`tcp_transport.cpp:1849-1861`）、`raftctl --snapshot`（`tools/raftctl/raftctl.cpp:43,139-140,277-303`） | Phase 6 上传前的"封版"触发；命令行运维 | 只有触发，不含上传 |
| R13 | 备份 CRC 校验/meta 约定 | `backup_snapshot.sh:85-105`（zlib CRC 校验）、`:107-113`（`backup.meta`）、`restore_snapshot.sh:27-45`（布局/防覆盖） | 归档 manifest 字段设计、下载后校验 | 脚本假设 v2 布局；`backup_sql_snapshot.sh` 的假设是错的（§7.2 T-09） |
| R14 | 指标注册 | `MetricsRegistry::RegisterCounter/Gauge/Histogram`（`metrics.h:69-73`）；现有快照/WAL 指标 `tcp_transport.cpp:1451-1457,1464-1476` | 新增 `archive_upload_*`/`pitr_restore_*` | 无注销句柄（R-TH-08 遗留） |
| R15 | hard_state 持久化 | `HardState`（`hard_state.h:33-45`；`Load/Save`） | PITR 恢复 term 的正确做法：复制/重建 hard_state | `hard_state` 未被打包进 PITR 脚本（§4.6 P0-3） |
| R16 | v1 快照导入 | `SnapshotFile`（`snapshot_file.h:35-49`）、`replicationd --import-v1-snapshot`（`replicationd.cpp:238-273`）、`SnapshotStore::Save`（`snapshot_store.cpp:136`） | 历史数据迁移到 v2/对象存储 | v1 只存日志前缀，恢复需重放 |

### 8.2 必须新增（Phase 6 交付物）

| 编号 | 新增接口/文件（建议路径） | 插入点/依赖 | 作用 | 验收要点 |
|---|---|---|---|---|
| N1 | `class ObjectStore`：`PutFile(local,key,error)`、`GetFile(key,local,error)`、`Delete(key,error)`、`List(prefix, vector<string>*, error)`、`Stat(key, ObjectStat*, error)` | 新文件 `src/include/replication/object_store.h`（doc10 计划）；实现放 `src/replication/`；加入 `src/replication/CMakeLists.txt` | 统一对象存储 Port（文件级 API，先满足快照/WAL 的整文件上传） | 错误码/幂等/重试语义写清；不抛异常 |
| N2 | `LocalObjectStore`（本地 content-addressed/目录型） | 新 `src/replication/local_object_store.cpp` | 无云环境/CI/测试的默认 backend；可作为"目录即对象存储"的兼容层 | 原子写（复用 `WriteFileAtomic`，`file_util.h:54`）；Put 幂等；List 稳定排序 |
| N3 | `S3ObjectStore`（或 `S3ObjectStore` stub） | 新 `src/replication/s3_object_store.cpp`；CMake 检测 SDK（当前仓库**无** SDK 依赖） | 真实云端；无 SDK/凭据时**显式 unsupported**（禁止伪造成功） | `ValidateConfig` 或 Build 阶段明确失败；不引入未声明的网络依赖 |
| N4 | 快照上传器/`SnapshotBackend`（`ObjectStoreSnapshotBackend`） | 插入 `SnapshotService::TakeSnapshotImpl` 发布成功之后（`snapshot_service.cpp:75-110`），或 `SnapshotStore::Save*` 完成后（`snapshot_store.cpp:208/431`）；需要 `ObjectStore` 注入 `SnapshotService`/`ReplicaServer` | 每次保存新一代后上传 `snap-<N>/{state.bin,MANIFEST}` + 上传 manifest | 上传失败不影响本地快照/不误报；幂等（同 index 重复上传）；可重试 |
| N5 | 快照 GC 前归档钩子 | `SnapshotStore::CleanupOlderThan`（`snapshot_store.cpp:515-524`）或 `SetKeepGenerations` 语义扩展；新增 `ArchiveGeneration(generation)` 回调 | "本地留 2 代，远端留 N 代"；删除前上传 | 钩子失败则不删除该代（或至少不静默）；删除/上传都有指标 |
| N6 | WAL 归档 sink（`class WalArchiveSink` / `ArchiveSegment(path, segment_name, error)`） | `WalLog::TruncateBefore` 的 archive 块（`wal_log.cpp:563-584`）；保留 `archive_dir_` 作为本地 sink，新增远端 sink | `copy_file` 替换为 `sink->Archive(...)`：先上传、校验、再删源段 | 上传失败 → 不删段、不推进 base（复用现有语义）；本地/远端可组合；活动段永不归档 |
| N7 | PITR 恢复工具/API（`PitrRestore` 或 `tools/pitr_restore`） | 新 `src/replication/pitr_restore.{h,cpp}` 或 `tools/`；复用 `WalLog` 的段格式解析（`wal_record.h:25-35`、`wal_log.cpp:201-265`）与 `SnapshotStore` 布局 | 从对象存储/本地归档：list → 选 `snapshot<=target` 最新 → 下载/校验 → 正确布局 `snap-<N>/` → 组装 WAL（只保留 `index<=target`、校验 magic `WLS1`/CRC/连续性、最后 index==target、允许 target==snapshot） → 写 `CURRENT` → 写/重建 `hard_state` → 写恢复元数据 | e2e：3 节点 → 写 → 快照 → 写 → 归档 → PITR 到 target → 查询值正确；term 不回退 |
| N8 | 归档 manifest/元数据格式 | 新文件（如 `ARCHIVE_MANIFEST`，字段：format/version、state_machine、node_id、snapshot_index+term、wal 段范围、CRC、created_at、source_uri） | 远端 list/verify/审计；PITR 选代与校验 | 向后兼容/版本字段；坏 manifest 显式失败 |
| N9 | 新配置字段 + 校验 | `config.h:86-87`（扩展 `object_store_uri` 语义）；`config.cpp:185-186`；`startup.cpp:269-272`（改"拒绝"为"解析+校验"）；新增字段（object store endpoint/region/凭据来源/retention/retry/upload_interval） | 让 Phase 6 可配置、可 fail-fast | 未知 scheme/缺凭据/不可达必须显式失败；不破坏 27 字段兼容 |
| N10 | CLI 接线 | `tools/bustub-replica/options.h:30-49`/`options.cpp:113-126`（新增 `--object-store-uri` 等）；`tools/replicationd/replicationd.cpp`（补 `--archive-dir` 并真正 `SetArchiveDir`；config `archive_dir` 生效） | 运维可用；修复"配了不归档" | 两个工具行为一致；`--check-config` 覆盖新字段 |
| N11 | 指标/事件 | `tcp_transport.cpp:1451-1482` 附近注册；或新 backend 内注入 `MetricsRegistry`（`metrics.h:69-73`） | 上传/下载/失败/延迟/落后量/归档段数 | 名称稳定、可测 |
| N12 | 测试与 CI | `test/recovery/snapshot_archive_test.cpp`、`wal_archive_test.cpp`、`object_store_test.cpp`、`pitr_restore_test.cpp`；`scripts/linux/ci.sh:32` 的 `TARGETS` 追加；新增 `verify_pitr.sh` 并加入 `ci.sh` | 防回归 | §7.3 用例全绿；CI 有 PITR 步骤 |
| N13 | 运维脚本整合 | `sync_archive_object_store.sh`（改为显式 backend/保留为逃生）、`backup_snapshot.sh`（可加 `--upload-uri`）、`deploy/`（systemd/K8s 增加 archive/object store 配置样例） | 端到端可部署 | 文档 + 样例 + smoke |
| N14 | hard_state/term 恢复 | PITR 工具内：复制原 `hard_state` 或按 `max(snapshot.last_term, WAL last term)` 重写 term、`voted_for=-1`；`raft_node.cpp:296-307`（LoadHardState）无需改，但工具要产出文件 | 避免 term 回退（§4.6 P0-3） | 恢复节点启动日志 `term >= last term`；多节点安全 |

### 8.3 按文件的改动点（最小集）

| 文件 | 改动 |
|---|---|
| `src/include/replication/object_store.h`（新） | `ObjectStore` Port + `ObjectStat`/错误类型 |
| `src/replication/local_object_store.cpp`（新） | 本地目录实现（复用 `file_util.h` 原子写） |
| `src/replication/s3_object_store.cpp`（新，可选） | SDK/凭据存在时实现；否则 stub 明确 unsupported |
| `src/include/replication/snapshot_store.h` / `.cpp` | 新增 `ListGenerations()`、`ArchiveGeneration`/GC 钩子、可配置 retention（接口层） |
| `src/replication/snapshot_service.cpp` | 发布成功后触发上传；把 `compact_wal` 失败纳入可见错误/指标 |
| `src/include/replication/wal_log.h` / `src/replication/wal_log.cpp` | `SetArchiveSink`；`TruncateBefore` 的 archive 块改为 sink 调用；补 fsync/校验/manifest |
| `src/include/replication/config.h` / `src/replication/config.cpp` / `src/replication/startup.cpp` | 扩展 `object_store_uri` + 新增字段 + 校验规则（替换 `:269-272` 的拒绝） |
| `src/bustub_replica/replica_builder.cpp` | B4 构造 ObjectStore/上传器；装配到 `SnapshotService`/`WalLog`；`ReplicaOwnedRuntime` 增加成员 |
| `src/include/bustub_replica/replica_app.h` | runtime 成员（ObjectStore/uploader）与析构顺序 |
| `tools/bustub-replica/options.*`、`tools/replicationd/replicationd.cpp` | CLI/配置接线；`replicationd` 补 `archive_dir` 接线 |
| `scripts/linux/pitr_restore.sh`、`scripts/linux/pitr_truncate_wal.py` | 修复或替换（推荐 C++ 版）；至少修 P0-1/P0-2/P0-3/P1-1 |
| `scripts/linux/sync_archive_object_store.sh` | 显式 backend/失败语义；或标记 deprecated |
| `test/**`、`scripts/linux/ci.sh` | 新测试 + CI 步骤 |
| `deploy/systemd/config.example`、`deploy/k8s/statefulset.yaml` | 归档/对象存储配置样例 |

### 8.4 风险与未知

1. **仓库没有网络客户端/SDK 依赖**（A 级：CMake 无 curl/openssl/aws/s3）；S3 实现要么引入第三方（需评估构建/许可证/跨平台），要么只交付 `LocalObjectStore` + 外部同步脚本，并**明确不声称 S3 完成**。
2. **对象存储一致性/重试**：Put/List 的最终一致性、分块上传、断点续传、幂等 key 需要设计；当前 `ObjectStore` 草图只有 `PutFile/GetFile`（doc10:237-241），不足以覆盖 List/Stat/Delete。
3. **上传与本地 GC 的竞态**：`CleanupOlderThan` 删除前必须完成上传；`TruncateBefore` 删除源段前必须完成上传并 fsync 目标；否则 PITR 归档出现空洞。
4. **`replicationd` 未迁移到 `ReplicaApp`**（doc24:394：R-P5-06，Phase 6 项）：Phase 6 若只在 `bustub-replica` 接线，daemon/部署路径仍然没有归档；要么先迁移，要么在两个入口重复接线（易漂移）。
5. **SQL 状态机快照是 SQP5 物理快照**（`sql_state_machine.cpp:679-716`），体积大、上传时间长；恢复必须使用兼容版本（SQL RPC 无版本协商，doc11 §7.1）。
6. **PITR 语义目前只有"按 index"，没有时间点**：`--target-index` 需要先知道 index；若要"按时间恢复"，还需记录 index↔时间映射（归档 manifest 可解决）。
7. **Windows/MSYS**：归档/PITR 脚本依赖 `cp/rsync/python3`；CI 只在 Linux/WSL 跑（`ci.sh`），Windows 侧未验证。
8. **文档口径需同步**：`docs/interview/*`、`docs/整合/03/04` 中"PITR 已做"的说法应改为"脚本在真实格式下未验证/不可用"（§4.7）。

### 8.5 完成定义（Phase 6 DoD 建议）

1. `ObjectStore` Port + `LocalObjectStore` 合入；S3 有 SDK 则实现、无 SDK 则显式 unsupported（配置错误信息明确）。
2. 快照上传 + WAL 归档 sink 端到端；上传失败不删本地/不推进 base，失败可观测、可重试。
3. PITR 工具/脚本能从本地归档和对象存储恢复：快照布局正确、WAL 截断正确（含 `WLS1`/CRC/连续性/最后 index==target）、`hard_state` 正确、`PITR_INFO` 含状态机/格式/term。
4. 配置/CLI：两个入口一致；`object_store_uri` 从"非空即错"变为"解析+校验"；未知 scheme/缺凭据 fail-fast。
5. 指标：上传/下载/失败/延迟/归档落后量可见；`/metrics` 无名字漂移（沿用 doc24 的 60 指标口径需更新并登记）。
6. 测试：§7.3 最小集全绿；CI 增加 PITR 端到端步骤；`lint_docs` 通过。
7. 文档：回填本文 + `11_Phase1-6` §6 + doc24 的 Phase 6 状态；诚实标注"对象存储 adapter 是否可用取决于 SDK/凭据"。

---

## 附录 A：本次运行时探针（C 级）命令与输出

> 环境：Windows 11 + MSYS Bash（本机无 rclone/aws/rsync）；仓库内 `build/bin/replicationd.exe`（2026-11-27 20:19）与 `build/bin/bustub-replica.exe`（2026-11-28 01:57）。所有探针目录在 `%TEMP%/p6probe`，未写入仓库。

### A.1 真实 WAL 段格式（只读 `artifacts/backup-verify`）

```text
wal-000000001.log  size=442  header[0:4]=b'WLS1'  start_index=1  base_term=0
records=13  first=(1, term=1, len=0)  last=(13, term=3, len=8)
snap-12/MANIFEST: version=2 last_index=12 last_term=3 state_bytes=124 state_crc=f073ccc1
```

结论：真实段头是 `WLS1`，而 `pitr_truncate_wal.py:44` 校验 `WALR` → P0-1 成立。

### A.2 原 PITR 恢复脚本（仓库版本，未修改）

```text
$ bash scripts/linux/pitr_restore.sh \
    --snapshot-archive <tmp>/snaparc --wal-archive <tmp>/walarc \
    --target-index 12 --output-dir <tmp>/out
[exit=1]  b"[pitr] no snapshot <= 12 ..."   # 该次调用被 MSYS 路径转换干扰，改用 Windows 风格路径
$ bash scripts/linux/pitr_restore.sh \
    --snapshot-archive 'C:/.../snaparc' --wal-archive 'C:/.../walarc' \
    --target-index 12 --output-dir 'C:/.../out2'
[exit=1]  bad segment magic: 'C:\...\walarc\wal-000000001.log'
留下：out2/snap/MANIFEST、out2/snap/state.bin（摊平、部分产物）
```

### A.3 隔离验证"摊平布局"是第二个 blocker

把 python 脚本复制到临时目录，仅把段头校验从 `WALR` 改为 `WLS1`（仓库脚本未动）：

```text
[truncate] rc=0  copied 1 segments, target=12, base=12
[raft] CURRENT:
version=1
base_index=12
segment=1:C:\...\fixed\raft\wal-000000001.log

[flattened layout]  replicationd ... --snapshot-dir <out>/snap --data-dir <out>/raft --state-machine kv
[exit=1] replicationd: recover failed: snapshot is older than the compacted wal (snapshot=0, wal=12)

[correct layout snap-12/] 同一 WAL 与快照，改成 <out>/snap/snap-12/{MANIFEST,state.bin}
[exit=0] listening ... log=12 term=0 ...   # term=0 暴露 P0-3（快照 last_term=3）
```

### A.4 `sync_archive_object_store.sh` 行为

```text
rclone/aws/rsync 均不存在（command -v 均为 missing）
1) --source <tmp>/src --target <tmp>/dst
   -> 创建了 dst，然后 "exec: rsync: not found" ; rc=127
2) --target 'oss://bucket/prefix'
   -> mkdir: cannot create directory 'oss://bucket/prefix': Invalid argument ; rc=1
      （Linux 上会静默建出本地 "oss:" 目录）
3) --bogus x            -> rc=2
4) --source  (缺值)     -> rc=1（unbound variable）
```

### A.5 配置/CLI 现状（源码核对 + 可运行二进制）

```text
$ ./build/bin/bustub-replica.exe --help | grep -E 'archive-dir|segment'
  --archive-dir <dir>  archive WAL segments here
  （无 --object-store-uri，无 --segment-bytes）
$ ./build/bin/replicationd.exe --help | grep -c 'archive-dir'
  0
说明：build/bin/replicationd.exe 是 2026-11-27 20:19 的旧构建（strings 中无 "object_store_uri"），
      其配置行为不代表当前源码；当前源码结论见 §5（config.cpp:185-186 / startup.cpp:269-272）。
```

---

## 附录 B：关键文件行数（当前树，`wc -l`）

| 文件 | 行数 | 文件 | 行数 |
|---|---|---|---|
| `src/include/replication/snapshot_store.h` | 98 | `src/replication/snapshot_store.cpp` | 552 |
| `src/include/replication/snapshot_file.h` | 51 | `src/replication/snapshot_file.cpp` | 165 |
| `src/include/replication/wal_log.h` | 116 | `src/replication/wal_log.cpp` | 608 |
| `src/include/replication/wal_writer.h` | 126 | `src/replication/wal_writer.cpp` | 295 |
| `src/include/replication/snapshot_service.h` | 164 | `src/replication/snapshot_service.cpp` | 458 |
| `src/include/replication/config.h` | 93 | `src/replication/config.cpp` | 197 |
| `src/include/replication/startup.h` | 55 | `src/replication/startup.cpp` | 288 |
| `src/replication/raft_node.cpp` | 1685 | `src/replication/tcp_transport.cpp` | 2471 |
| `src/bustub_replica/replica_builder.cpp` | 468 | `src/include/bustub_replica/replica_app.h` | 327 |
| `tools/bustub-replica/main.cpp` | 76 | `tools/bustub-replica/options.cpp` | 245 |
| `tools/replicationd/replicationd.cpp` | 538 | `scripts/linux/ci.sh` | 212 |
| `scripts/linux/sync_archive_object_store.sh` | 28 | `scripts/linux/pitr_restore.sh` | 48 |
| `scripts/linux/pitr_truncate_wal.py` | 91 | `scripts/linux/backup_snapshot.sh` | 114 |
| `scripts/linux/restore_snapshot.sh` | 42 | `scripts/linux/backup_sql_snapshot.sh` | 47 |

---

*本文为 Phase 6 开工前的只读盘点；所有"现状"均可在上述 file:line 复核。若与后续实现冲突，以代码为准并回填本文状态。*
