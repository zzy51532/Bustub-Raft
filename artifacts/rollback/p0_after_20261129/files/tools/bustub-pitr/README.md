# bustub-pitr（Phase 7 P2b）

对象存储归档 → **精确 PITR 恢复**的运维 CLI。把 `file://`（以及将来其它 `ObjectStore`
后端）里的快照世代 + WAL 归档恢复成 `replicationd` 能直接加载的本地目录：

```
<out>/snap/snap-<N>/{MANIFEST,state.bin}   # SnapshotStore 只认 snap-<N>/（不摊平）
<out>/raft/{CURRENT,wal-*.log}             # 精确截断到 target index 的 WLS1 段
<out>/raft/hard_state.bin                  # HST1：term = max(快照 term, 重放记录 max term)，voted_for=-1
<out>/hard_state.bin                       # 同一份 HST1（pitr_restore.sh 布局兼容副本）
<out>/PITR_INFO                            # 可审计恢复元数据
<out>/PITR_WAL_META                        # WAL 截断细节（机器可读）
```

## 用法

```bash
bustub-pitr restore --object-store-uri URI --archive-prefix P \
    (--snapshot-index N | --target-index N | --target-time TS) \
    --out DIR [--force] [--timeline PATH] [--state-machine kv|log]
```

| 参数 | 含义 |
| --- | --- |
| `--object-store-uri URI` | 对象存储 URI：`file:///abs/root`、`/abs/root`、`C:/abs/root`（本 build 只有本地 adapter；`s3://` 显式 unsupported → 退出 2） |
| `--archive-prefix P` | 归档命名空间：快照在 `<P>/snapshots/snap-<N>/`、WAL 在 `<P>/wal/`；`""` = URI 根 |
| `--snapshot-index N` | 只恢复 `snap-<N>`（不重放 WAL；可再叠加 `--target-index` 钉死 base） |
| `--target-index N` | 选 `index <= N` 的最大快照，重放 WAL 到 `N`（PITR） |
| `--target-time TS` | 用 **WalTimeline** 把时间解析成 index 后按 `--target-index` 恢复。`TS` = Unix 毫秒或 `YYYY-MM-DDTHH:MM:SS[.mmm]Z`（UTC）。时间线来源（P0-2 闭环）：缺省读取**归档集合**里的 `<P>/wal/wal_timeline.jsonl`（`wal_archive.manifest` 记录其 size/crc/index_range/sha256，`FetchFrom` 校验后才使用）；`--timeline PATH` 是显式本地兜底。归档集合没有 timeline → **明确报错退出 3，不猜** |
| `--out DIR` | 输出目录（非空需要 `--force`） |
| `--force` | 只清理本工具自己的产物（`snap/`、`raft/`、`hard_state.bin`、`PITR_INFO`、`PITR_WAL_META`），不动用户其它文件 |
| `--state-machine kv\|log` | 只写进 `PITR_INFO` 元数据，不影响恢复字节 |

## 退出码（与 `scripts/linux/pitr_restore.sh` 逐值对齐）

| 码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 2 | 参数/用法错误、输出目录非空且未加 `--force`、对象存储 URI 在本 build 不可用 |
| 3 | 快照归档/timeline 缺失或非法（MANIFEST/ARCHIVE_META/state_crc）、恢复产物自检失败、输出写失败 |
| 4 | `target <= 所选快照 index`（PITR 必须晚于快照 base） |
| 5 | WAL 归档缺段/不连续（含整份 WAL 归档缺失） |
| 6 | WAL 段头/记录 CRC 或格式损坏 |
| 7 | WAL 归档在 target 之前结束（最后 index != target） |

## 实现要点

* **只读对象存储、只写输出目录**：不改 wire / disk / `WalLog` 磁盘格式，不改
  `SnapshotStore` / `ReplicaServer` 公共 API（本工具全部代码在 `tools/bustub-pitr/`）。
* 快照：`SnapshotArchiver::ListArchived` 选世代 + `SnapshotArchiver::FetchGeneration`
  下载（内部已做 MANIFEST ⇄ ARCHIVE_META ⇄ state.bin size/CRC 交叉校验），本地再独立
  复核一次 MANIFEST/state_crc。
* WAL：`wal_archive::FetchFrom` 下载（manifest / 段头 / 记录 CRC / SHA-256 / 段连续性
  严格校验）后按 `(snapshot_index, target]` 取记录。
* 写 WAL/hard_state **复用 C++ 写路径**：`WalLog`（`SetBaseIndex(snapshot)` + `Open` +
  `AppendBatch` 写 WLS1 段 + `CURRENT`）与 `HardState`（HST1）。**不需要新增
  `PitrWriter`**；写完后用 `wal_archive::ListSegments` / `ScanRecords` 回读自检
  （最后 index 必须精确等于 target）。
* 时间线：只经 `WalTimeline::Scan/LookupRecordAtOrBefore`；损坏行/空时间线/找不到
  `<= TS` 的记录都报 3，绝不退化成"猜一个 index"。

## 测试

```bash
# 内核自测（自造真实 WLS1 段 + 真实 SnapshotArchiver 归档到 file://；16 个用例）
./build-linux/bin/bustub-pitr-test          # 或 ctest -R bustub-pitr-test

# file:// 归档 e2e：真实 artifacts/backup-verify 产物 + 真实 replicationd 恢复查询
python3 scripts/linux/pitr_cli_e2e.py --build-dir build-linux
```

`pitr_test.cpp` 覆盖：index 模式、time 模式（含记录间时间）、缺 timeline、timeline 对象缺失/
损坏（校验和与结构两类）、manifest 的 timeline 指纹、半上传（manifest 未发布）拒绝、
坏 WAL、缺 WAL、缺段、提前结束、坏快照、target==快照、`--force` 策略、不支持 URI、
时间参数解析。`pitr_cli_e2e.py` 额外用真实 `replicationd` 验证恢复后 kv 状态精确等于
"快照 base + WAL 重放到 target"。
