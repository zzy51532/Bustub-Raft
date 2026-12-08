# P7 P1 归档闭环（Archive Coordinator）验收证据

> 变更时点：2026-11-28 16:20–16:39（Asia/Shanghai）。执行：Agent「p7-p1-archive-coordinator」。
> 构建/验证环境：WSL Ubuntu，`build-linux`（RelWithDebInfo，Ninja）。**未触碰 `build/`**。

## 1. 交付物

### 新增

| 文件 | 说明 |
|---|---|
| `src/include/bustub_replica/archive_coordinator.h` | 归档调度器公开 API：`Start` / `Stop(flush)` / `RunOnce` / `EnqueueSnapshot` / `EnqueueWal` / `Status` |
| `src/bustub_replica/archive_coordinator.cpp` | 后台单线程 worker + 有界队列；周期扫描快照完整代 / WAL 归档段；幂等；失败重试指数退避；`archive_state.json` 持久化 |
| `test/replica/archive_coordinator_test.cpp` | 7 个用例：禁用 / 周期归档 / 失败重试退避恢复 / 状态持久化+重启续传 / Stop flush / RunOnce / 无本地目录 no-op |

### 修改（均在 `src/bustub_replica` 工具/装配层，未改 `src/replication/**`）

| 文件 | 变更 |
|---|---|
| `src/include/bustub_replica/replica_app.h` / `replica_app.cpp` | 可选创建并启动 coordinator；`Stop()` 先 `coordinator.Stop(true)` 再停 txn monitor/HTTP/server；Start 失败逆序回滚 |
| `tools/bustub-replica/options.h` / `options.cpp` | 追加 `--archive-now`（整串精确匹配，既有 flag 解析顺序/语义不变） |
| `tools/bustub-replica/main.cpp` | Build 之后、Start 之前执行一次 `Coordinator()->RunOnce()`；成功 0 / 失败 1 |
| `src/bustub_replica/CMakeLists.txt` | **仅**在 `bustub_sql_replica` 源列表追加 `archive_coordinator.cpp`（未动任何 CMake 规则/顶层 CMake） |
| `test/replica/replica_app_test.cpp` | 追加 App 级用例：coordinator 随 App Start/Stop、Stop flush 落盘状态文件 |

`SnapshotService` / `RaftNode` / wire / disk / 61 API / `src/replication/**` / 顶层 CMake 零改动。

## 2. 构建（build-linux，WSL）

```bash
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
ninja -C build-linux archive_coordinator_test replica_app_test replica_builder_test \
      replica_archive_service_test bustub-replica
```

结果：`NINJA_OK`，5 个目标全部构建成功（`build.log`）。

## 3. 测试结果（全部 PASS）

| 测试 | 用例数 | 日志 |
|---|---|---|
| `archive_coordinator_test` | **7 passed** | `archive_coordinator_test.log` |
| `replica_app_test` | 12 passed | `replica_app_test.log` |
| `replica_builder_test` | 23 passed | `replica_builder_test.log` |
| `replica_archive_service_test` | 16 passed | `replica_archive_service_test.log` |
| `ctest -R "ArchiveCoordinatorTest\|ReplicaAppTest\|ReplicaBuilderTest\|ReplicaArchive"` | **58/58 passed**（3.75s） | `ctest_p1.log` |

额外回归（App 生命周期相邻，非要求项）：`s4_lifecycle_regression_test` 7 passed、`replica_embedded_test` 3 passed、`replica_no_setter_after_start_test` 2 passed（对应 `*.log`）。

### P1 五类验收 → 证据

| 要求 | 用例/证据 |
|---|---|
| 周期归档（快照完整代 + WAL 段，interval_ms 可配） | `PeriodicallyArchivesSnapshotsAndWal`：2 代快照 + WAL manifest 落地；半截代 `snap-7` 未上传 |
| 失败重试 + 退避 | `FailureRetriesWithBackoffThenRecovers`：用普通文件占住对象存储根目录稳定注入失败；3 次尝试（2 次退避重试）后记录 `last_error`；恢复后显式入队重试成功 |
| 状态持久化 / 重启续传 | `StatePersistsAcrossRestartAndResumes`：`archive_state.json` 含 4 个字段；新实例从同 `data_dir` 恢复 last=9/4，跳过已归档内容；运行中新增第 12 代后自动续传 |
| Stop flush | `StopFlushDrainsQueuedWorkAndPersistsState`：大 interval 下入队后立即 `Stop(true)`，返回前完成上传 + 状态落盘 |
| 无对象存储时禁用 | `DisabledWithoutObjectStoreNeverStarts`：`Enabled()==false`、Start/Enqueue/RunOnce 全拒绝、不产生状态文件 |
| ReplicaApp 集成（object_store_uri 非空启动，Stop 先停 coordinator） | `ReplicaAppTest.ArchiveCoordinatorStartsAndStopsWithApp`：NEW→RUNNING→STOPPED、Stop 后 server 已 reset、状态文件落盘 |

## 4. CLI smoke（`smoke.sh` / `smoke.log`）

| # | 场景 | 结果 |
|---|---|---|
| 1 | `--help` 含 `--archive-now`；`--version` / `--check-config` 不回归 | PASS |
| 2 | 无对象存储 + `--archive-now` | **exit=1** + 明确错误；未写状态文件 |
| 3 | 有对象存储 + 空快照目录 | **exit=0**；`archive_state.json`（4 字段）落盘 |
| 4 | 真实 WAL 归档段经 CLI 上传 `file://` | **exit=0**；远端 `wal/wal_archive.manifest` + 段文件落地；`last_wal_index=4` 持久化 |
| 5 | 重复 `--archive-now`（幂等） | exit=0 |

## 5. 回滚

变更前源码快照 + 回滚脚本在 **`%TEMP%\p7_p1_backup\`**（`files/` + `SHA256SUMS` + `NOTE.md`）。
回滚：恢复 11 个文件 → 删除 3 个新增文件 → 重跑 `cmake -S . -B build-linux ...` + 重建。

```bash
BK=/mnt/c/Users/Administrator/AppData/Local/Temp/p7_p1_backup
(cd "$BK/files" && find . -type f -print0 | while IFS= read -r -d '' f; do
   cp -a "$f" "/mnt/c/Users/Administrator/Desktop/bustub-master/${f#./}"; done)
rm -f src/include/bustub_replica/archive_coordinator.h src/bustub_replica/archive_coordinator.cpp \
      test/replica/archive_coordinator_test.cpp
```

## 6. 编译告警检查（额外）

用仓库 Debug 档告警口径（`-Wall -Wextra -Werror -Wno-unused-parameter -Wno-attributes -fsyntax-only`）
对 7 个改动 TU（`archive_coordinator.cpp` / `replica_app.cpp` / `replica_builder.cpp` /
`archive_coordinator_test.cpp` / `replica_app_test.cpp` / `main.cpp` / `options.cpp`）全部 OK，
无新增告警。

## 7. 约束核对

- [x] 只做 P1 归档闭环；未改 wire / disk / 61 API / 顶层 CMake；`src/replication/**` 0 个文件改动。
- [x] 未改 `SnapshotService` / `RaftNode` 方法体。
- [x] `build/`（Windows 构建目录）0 个文件改动（其内 16:15 的产物早于本任务开始时间）。
- [x] 构建/测试/冒烟全部在 `build-linux` 完成，失败回退方案见上。
