# Phase 7 P4c：disk_format.sha256 重基线记录（4 个 WAL 文件）

> 背景：Phase 7 P2a（WAL timeline sidecar）对下列 4 个 WAL 文件做了**纯追加**改动；
> 改动不涉及任何落盘字节格式（时间线写在独立 `<wal_dir>/wal_timeline.jsonl`）。
> Phase 5 冻结的原始哈希在此留档，C1 门禁基线更新为 Phase 7 P2a 之后的哈希。
>
> **P4c 本身未修改任何 `src/` 生产文件**（本次只改 `test/`、`scripts/linux/ci.sh`、
> `tools/bustub-pitr/pitr_test.cpp`、`docs/`）。C1 其余 21 个文件（含
> `snapshot_store.*` / `snapshot_file.*` / `wal_record.*` / `wal_file.*` / `hard_state.*` /
> `sql_command.*` / SQP5 等）sha256 **全部未变**；证据见
> [`frozen_header_diffs.txt`](frozen_header_diffs.txt)（逐行 diff 全部是 timeline sidecar
> 的纯追加内容）。

| 文件 | Phase 5 冻结 sha256 | Phase 7 P2a 后 sha256 |
|---|---|---|
| `src/include/replication/wal_log.h` | `d44fe357225d3e905d020fe49baa80778c30d5e7cade2a0c027c765d95bf9135` | `635305af952129cfab3725d330cfe4c8c7209f1ee10f5ac6b41a36102499b38f` |
| `src/include/replication/wal_storage.h` | `4963c0371b59ac9c3bbff8bc2f3799d630ca8dfe73a546d7000a78dc4e0d7490` | `5d424c93b0f5fddc7cfce4243f1602f713a9707ad6d337368483cbc8cc5ea111` |
| `src/include/replication/wal_writer.h` | `82b92aeeea674359d84f24ac19cb3989ebab28127f77468c48949c50fe56798d` | `0b1ce9b43f6f34c4276a69af7ed929c8b04b7b6c6818f61f0e3c7f54da968962` |
| `src/replication/wal_writer.cpp` | `1d21a3722bef615df439db66ab6cb3a2ec243f11d3f516f63f106d2ef17bfc71` | `ad8d1cb9ab308f72eb44b15a4afe37bc47d26d7780e93d579d0460b073ef6bec` |

## 复现

```bash
bash artifacts/ci/p7_p4c/diff_frozen_headers.sh > artifacts/ci/p7_p4c/frozen_header_diffs.txt
# 确认 diff 仅为 timeline sidecar 追加后，更新基线 4 个哈希：
# （脚本保留在此目录，已执行；当前基线即 Phase 7 P2a 后哈希）
bash scripts/linux/verify_phase6.sh --static-only   # C1/A2/A3/S2 应 PASS
```
