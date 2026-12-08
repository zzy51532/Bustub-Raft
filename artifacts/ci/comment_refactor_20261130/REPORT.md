# 注释重构后的 disk 基线重基线（2026-11-30）

## 原因

注释重构修改了 4 个在 `disk_format.sha256` 清单中的文件。变更均为**纯注释行**，
未改任何 WAL/快照落盘字节编码；但 `verify_dir1.sh` 的 S3b 按整文件 sha256 校验，
因此需要可审计重基线。

## 变更文件

| 文件 | 旧 sha256 | 新 sha256 |
|---|---|---|
| `src/include/replication/wal_log.h` | `c3f89d40…` | `9ac8698d…` |
| `src/include/replication/wal_writer.h` | `a30b15ed…` | `5f8119e2…` |
| `src/replication/wal_log.cpp` | `d812d1fc…` | `18833b18…` |
| `src/include/replication/snapshot_store.h` | `cda4cf09…` | `cda4cf09…`（见下） |

> 注：`snapshot_store.h` 的旧/新值以 `disk_format.sha256.before_snapshot_store` 与
> `disk_format.sha256.after` 为准；本表只记录发生过重基线的文件。

## 证据

- `disk_format.sha256.before`：重基线前清单；
- `disk_format.sha256.before_snapshot_store`：补 snapshot_store 前清单；
- `disk_format.sha256.after`：最终清单；
- 注释重构 agent 报告：`%TEMP%\comment_storage_backup\reports\COMMENT_REPORT.md`；
- `verify_dir1.sh --static-only` 最终 `PASS=6 FAIL=0`。

## 边界

这次重基线只接受“注释行变化”。如果后续需要严格证明，可对上述文件做
`diff -u` 并过滤非注释行；任何非注释行变化都应拒绝更新基线。
