# P0-2 归档 timeline 与快照/WAL 一致性集合（完成证据）

对应 `docs/整合/37_未完成项优先级与执行计划.md` §P0-2。目标：让
`ArchiveCoordinator / ReplicaArchiveService` 归档 WAL 时把 `wal_timeline.jsonl` 一起
形成**可校验的归档集合**，使 `bustub-pitr --target-time` 只从归档集合闭环恢复；
缺 timeline 明确 `exit 3`，半上传不发布。约束：不改 wire/disk 字节格式、不改
ReplicaServer 61 API、不触碰 `build/`、失败可回退。

## 1. 回退基线（改动前备份）

- 备份目录：`C:\Users\Administrator\AppData\Local\Temp\p0_archive_backup\`（`%TEMP%\p0_archive_backup`）
- 共 138 个文件：`src/include/replication/*.h`、`src/replication/*`、`src/include/bustub_replica/*.h`、
  `src/bustub_replica/*`、`tools/bustub-pitr/*`、`test/replica/*`、`scripts/linux/pitr*`、CMake 快照。
- 改动补丁（相对备份的 unified diff，仅 P0-2 自己改的文件）：
  `artifacts/p0_2_timeline/p0_2_changes.patch`（1875 行；`patch -R` 可回退）。
- 注意：同一 workspace 的 P0-1/P0-3 工作流也修改过 `wal_log.* / object_store_test.cpp /
  wal_timeline_test.cpp`，**回退时只恢复本目录 README §2 列出的文件**，不要整目录覆盖。

## 2. 改动文件（17 个）

| 文件 | 作用 |
|---|---|
| `src/include/replication/wal_timeline.h` / `src/replication/wal_timeline.cpp` | 公开 `kTimelineFileName`；新增只读严格校验 `ValidateTimelineText/WalTimelineFileInfo`（坏行/重复 index/ts 回退都拒绝、不截断尾巴） |
| `src/include/replication/wal_archive.h` / `src/replication/wal_archive.cpp` | manifest 增加可选 `TimelineInfo`（文件名/bytes/crc32/records/index_range/sha256）；`CopyTo` 新增 5 参重载（严格校验并上传 timeline，**manifest 最后发布**）；`FetchFrom` 下载并校验 timeline；`Verify` 校验 timeline 指纹 |
| `src/include/bustub_replica/replica_archive_service.h` / `.cpp` | `ReplicaArchiveOptions::wal_timeline_path`；`ArchiveWal()` 调 5 参 `CopyTo`（段 + timeline 同批上传） |
| `src/bustub_replica/replica_builder.cpp` | `wal_timeline_path = ResolveWalTimelinePath(config)`（与 WalWriter 注入同一路径口径） |
| `src/include/bustub_replica/archive_coordinator.h` / `src/bustub_replica/archive_coordinator.cpp` | 注释同步；`ProcessWal` 对"已归档但 manifest 无 timeline"的历史集合自动补传一次，之后随新段同批上传 |
| `tools/bustub-pitr/pitr_restore.h` / `pitr_restore.cpp` / `main.cpp` | `--target-time` 先 `FetchFrom` 下载并校验归档集合（含 timeline），再解析时间→index；缺 timeline/对象缺失/结构损坏 → 3；`--timeline` 仅作显式兜底 |
| `tools/bustub-pitr/pitr_test.cpp` | 生产上传路径发归档；新增 manifest 指纹、缺 timeline 对象、结构损坏 timeline、半上传等用例（21/21） |
| `test/replica/replica_archive_service_test.cpp` | 新增 timeline 上传/manifest 指纹/上传顺序/缺 timeline/损坏/半上传/Fetch 往返等 5 个用例（25/25） |
| `test/replica/archive_coordinator_test.cpp` | 新增"协调器 RunOnce 把 timeline 纳入集合并可 Fetch"用例（13/13） |
| `tools/bustub-pitr/README.md`、`scripts/linux/pitr_cli_e2e.py` | 文档同步；e2e 手写 manifest 补 `timeline=` 行、时间线先于 manifest 写入 |

归档 manifest 示例（真实产物，见 `sample/`）：

```text
format=1
segment_count=1
first_index=1
last_index=8
total_bytes=284
timeline=wal_timeline.jsonl bytes=344 crc32=ae5496a5 records=8 first_index=1 last_index=8 sha256=b9441d...
segment=wal-000000001.log start_index=1 last_index=8 records=8 base_term=0 bytes=284 crc32=aaff041e sha256=2346589f...
```

`timeline=` 是**可选增量字段**：旧 manifest（无该行）仍可解析/校验/Fetch（`has_timeline=false`），
`format` 仍为 1；有 timeline 的新归档才写该行。`wal_timeline.jsonl`/manifest 是归档元数据文本，
**不属于 WAL/Snapshot/HardState/wire 磁盘格式**；WAL 段字节与 `wal_log.cpp` 写出的完全一致。

## 3. 闭环语义（对应 P0-2 验收）

1. **上传**：段 → `wal_timeline.jsonl` → manifest；manifest 最后发布，因此远端出现 manifest
   ⇔ 段 + timeline 已完整上传（半上传不会被当成完整归档）。
2. **manifest 指纹**：timeline 文件名 / size / crc32 / records / index_range / sha256。
3. **下载**：`FetchFrom` 逐文件核对 size/crc32/sha256 并把 timeline 落到本地目录，最后
   `Verify` 复核"manifest == 磁盘段 + timeline"。
4. **PITR**：`--target-time` 默认读归档集合里的 timeline（经 manifest 校验）；缺 timeline /
   对象缺失 / 损坏 = `exit 3` 且报错含 `timeline` + `refusing to guess`，绝不按时间猜 index。
5. **完整性**：timeline 结构损坏（坏 JSONL 行/重复 index/ts 回退）在上传阶段即拒绝，
   一个对象都不发布；远端结构损坏（即使校验和一致）在 Fetch/PITR 阶段拒绝。

## 4. 验证（Linux / WSL，2026-11-29）

构建目录 `build-linux`（未触碰 `build/`）。原始日志见 `linux/`。

| 验证项 | 结果 | 日志 |
|---|---|---|
| `replica_archive_service_test` | **25/25 PASS** | `artifacts/p0_2_timeline/linux/replica_archive_service_test.log` |
| `object_store_test` | **35/35 PASS** | `artifacts/p0_2_timeline/linux/object_store_test.log` |
| `snapshot_archiver_test` | **12/12 PASS** | `artifacts/p0_2_timeline/linux/snapshot_archiver_test.log` |
| `wal_archive_test` | **24/24 PASS** | `artifacts/p0_2_timeline/linux/wal_archive_test.log` |
| `bustub-pitr-test` | **21/21 cases PASS** | `artifacts/p0_2_timeline/linux/bustub-pitr-test.log` |
| `scripts/linux/pitr_test.py` | **15/15 PASS** | `artifacts/p0_2_timeline/linux/pitr_test_py.log` |
| `wal_timeline_test`（回归） | 24/24 PASS | `wal_timeline_test.log` |
| `archive_coordinator_test`（回归） | 13/13 PASS | `archive_coordinator_test.log` |
| `replica_builder_test` / `replica_app_test`（回归） | 23/23、12/12 PASS | 同名日志 |
| `scripts/linux/pitr_cli_e2e.py`（真实 replicationd，回归） | 7/7 PASS | `pitr_cli_e2e.log` |
| `verify_phase6.sh --static-only` | **PASS**（disk-25 25/25 未变、61 API 65/61 逐字不变） | `verify_phase6_static.log` |

新增用例覆盖（验收逐条）：
- 完整归档 → `--target-time` 恢复成功（`pitr_test.target-time-restore` 等，目标 index/timeline 来源/PITR_INFO 全断言）；
- 缺 timeline（manifest 无 timeline 行 / manifest 有但对象缺失）→ `exit 3`，不猜；
- timeline 损坏（远端字节被篡改 → checksum；manifest+timeline 同步改成坏 JSONL → 结构校验）→ `exit 3`；
- 半上传（段/timeline 上传成功、manifest 注入失败）→ 远端无 manifest，PITR 拒绝；修复后重发可恢复；
- 上传顺序 = 段 → timeline → manifest 最后（测试记录成功写事件并逐项断言）。

## 5. 边界说明

- 归档集合**不含 timeline**（旧版本归档 / timeline 未启用）仍可 `--target-index` 恢复；
  `--target-time` 明确 `exit 3`。若 manifest 已声明 timeline 但对象缺失 = 集合不完整，
  即使显式给 `--timeline` 也拒绝（"只认完整集合"）；`--timeline` 兜底只适用于归档集合
  本来就没有 timeline 声明的情况。
- timeline 为空文件（0 条记录）合法上传，但 `--target-time` 明确 `exit 3`（no records）。
- Windows 侧未在本任务构建（`build/` 由并行工作流占用）；改动均为标准 C++17 + `std::filesystem`，
  无新增平台相关代码，`_WIN32` 路径仅复用了已有的 `WriteFileAtomic`/`LocalObjectStore`。
