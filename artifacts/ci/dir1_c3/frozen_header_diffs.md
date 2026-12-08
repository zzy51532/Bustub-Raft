# 方向一 C3/C4：frozen disk-25 里 4 文件的重基线证据

生成时间：2026-11-29T02:10Z（UTC）
对比基准：`%TEMP%\dir1_c3_backup\files`（C3/C4 改动之前的工作区）
完整逐行 diff：`logs/source_diff_vs_backup.log`；哈希校验：`logs/disk_format_check.log`（25/25 OK）

## 结论

只改了以下 4 个"disk 25"文件的**代码/头文件**：

| 文件 | 改动性质 | 是否改落盘字节格式 |
|---|---|---|
| `src/include/replication/wal_log.h` | 新增 `WalLogTestStage` 枚举、`SetTestResetHook`（**默认 nullptr**）、`NotifyTestReset` 私有声明与一个函数指针字段 | **否**（未改 `Segment` 结构、段文件头、记录编码、manifest 文本格式） |
| `src/replication/wal_log.cpp` | `Reset()` / `TruncateBefore()` 在既有步骤之间插入探针调用（默认 nullptr 时零行为变化） | **否** |
| `src/include/replication/snapshot_store.h` | 新增 `SnapshotStoreTestStage` 枚举、`SetTestStageHook`（**默认 nullptr**）、`PublishLocked/DiscardPath/NotifyTestStage` 私有声明与阈值字段 | **否**（未改 MANIFEST 文本字段、state.bin 内容、目录命名规则；`snap-N.retired-*` 是被 `Scan` 忽略的过渡目录，不参与正式代） |
| `src/replication/snapshot_store.cpp` | 发布顺序硬化（state.bin→MANIFEST→fsync(tmp)→rename→fsync(parent)→清理旧代）；同 index 换代走 retired 过渡；保存失败清理 tmp；`Scan` 要求 MANIFEST；`CleanupBroken` 扩展半截形态；接入 S-2/S-3 探针 | **否**（MANIFEST 字段/CRC/格式、state.bin 字节、正式代目录名 `snap-<index>` 全部不变） |

> 说明：`Scan()` 现在要求正式代目录**同时存在 MANIFEST**。这不是磁盘格式变更，而是把 doc34 §4
> "`Scan()` 只认 `snap-<数字>/MANIFEST` 完整目录"的既有契约落到实处（此前缺 MANIFEST 的目录会被
> `LatestIndex()` 误当最新代）。`CleanupBroken` 新增清理 `take-*.bin` / `incoming-*.part` /
> `snap-*.tmp` / `snap-*.retired-*` / 缺 MANIFEST 目录——都是"不是正式代"的形态。

## sha256（旧 → 新）

```text
src/include/replication/wal_log.h
  旧 635305af952129cfab3725d330cfe4c8c7209f1ee10f5ac6b41a36102499b38f
  新 fd94cd779beaabe00ac2d3cd88b1ef851c5049a6499b2db60cbfaeafa4a31114

src/replication/wal_log.cpp
  旧 3350c2da570051c1da15b9d1ddb97145dae55a995eadb0040a047f0c7b106ce9
  新 1dabc5e2fe552a9c1dd7ca7d88d6b6b1f0b591da86a5d0f16215c6736ba32a88

src/include/replication/snapshot_store.h
  旧 d8edcf6e4e0db92980fd63727b437d8033f3ab33c2c7724d4b3bc02c5f38479d
  新 439471638c5d496b8f7cc3cd14a35818e5fe6e90ef8b4459e4098afb85491efd

src/replication/snapshot_store.cpp
  旧 8e1fbadc14ae6f02ee0a6df0fa2952ed49b8f68667fdc99fe7fb90a339f0b6d4
  新 1ccefaa8552df1e22c6a7d2c5a2524e1d61baf1dbd64c248e8fb1ebf7786e70b
```

其余 **21 个 disk-25 文件哈希未变**（`sha256sum -c artifacts/ci/p5_s1_baseline/disk_format.sha256` → 25/25 OK）。
重基线前的完整旧值留档：`artifacts/ci/dir1_c3/disk_format.sha256.before_c3`。

## 逐行 diff 摘录（完整版见 `logs/source_diff_vs_backup.log`）

### `src/replication/wal_log.cpp`（仅探针，零格式变化）

```diff
@@ WalLog::Reset
   segments_.clear();
   total_records_ = 0;
   tracked_bytes_ = 0;
   tracked_segments_ = 0;
+  // 方向一 C4 / doc34 I-5：旧段已全部删除、新段尚未建立（"半重置"最危险的窗口）。
+  NotifyTestReset(WalLogTestStage::kResetSegmentsRemoved);
   if (!CreateSegment(base_index_ + 1, error)) {
     return false;
   }
+  // 方向一 C4 / doc34 I-5：新段已建立（已 fsync）、CURRENT manifest 尚未更新。
+  NotifyTestReset(WalLogTestStage::kResetNewSegmentCreated);
   return SaveManifest(error);
@@ WalLog::TruncateBefore
     kept.push_back(segment);
   }
+  // 方向一 C4 / doc34 S-5：部分旧段已从磁盘删除、base/manifest 尚未更新。
+  NotifyTestReset(WalLogTestStage::kTruncateSegmentsRemoved);
   segments_ = std::move(kept);
```

实现（默认 nullptr 时编译器可完全内联为无操作）：

```cpp
void WalLog::NotifyTestReset(WalLogTestStage stage) {
  if (test_reset_hook_ != nullptr) {
    test_reset_hook_(stage);
  }
}
```

### `src/replication/snapshot_store.cpp`（发布顺序 + 半截形态 + 探针）

```diff
@@ Save / SaveFromFile 的发布段（旧）
-  SyncDirectory(tmp_path);  // state.bin/MANIFEST 的目录项先落盘
-
-  // 原子发布：先把旧同名目录挪走（正常不会存在），再 rename。
-  RemoveAllPublishedPath(final_path, &fs_error);
-  RenamePublishedPath(tmp_path, final_path, &fs_error);
-  if (fs_error) { ... "cannot publish snapshot generation" ... }
-  SyncDirectory(dir_);  // 让"这一代出现了"这件事对掉电可见
-  CleanupOlderThan(Scan());
+  SyncDirectory(tmp_path);
+  NotifyTestStage(SnapshotStoreTestStage::kManifestWritten);   // S-2b
+  if (!PublishLocked(tmp_path, final_path, error)) {
+    DiscardPath(tmp_path);                                     // 失败不留下正式代
+    return false;
+  }
+  NotifyTestStage(SnapshotStoreTestStage::kPublished);         // S-3
+  CleanupOlderThan(Scan());
```

`PublishLocked`（C4 的原子发布核心）：

```cpp
// 目标已存在（同一 index 重装/重打）时不能"先删旧代再 rename"：
// 先把旧代 rename 成 snap-N.retired-X（Scan 不认），再 rename tmp→final；
// 发布失败把 retired 放回，成功后才删除 retired。任何时刻都有一代完整快照可读。
const bool final_exists = std::filesystem::exists(final_path, fs_error);
if (final_exists) {
  retired_path = final_path + ".retired-" + std::to_string(++retire_seq_);
  RenamePublishedPath(final_path, retired_path, &fs_error);
  if (fs_error) { ... return false; }
}
RenamePublishedPath(tmp_path, final_path, &fs_error);
if (fs_error) {
  if (!retired_path.empty()) { RenamePublishedPath(retired_path, final_path, &ignored); }
  ... return false;
}
SyncDirectory(dir_);            // 父目录 fsync：rename 对掉电可见
if (!retired_path.empty()) { RemoveAllPublishedPath(retired_path, &ignored); }
```

`Scan()`（把 doc34 §4 契约落地）：

```diff
     if (end == nullptr || *end != '\0' || index <= 0) {
       continue;
     }
+    // Scan() 只认 snap-<数字>/MANIFEST 完整目录；缺 MANIFEST 的是"发布不完整"形态。
+    if (!std::filesystem::exists(entry.path() / "MANIFEST", error)) {
+      continue;
+    }
     generations.push_back(Generation{static_cast<int>(index), entry.path().string()});
```

`CleanupBroken()` 半截形态矩阵（目录：tmp/retired/缺 MANIFEST；文件：take-*.bin/incoming-*.part）。

## 验证

```text
$ sha256sum -c artifacts/ci/p5_s1_baseline/disk_format.sha256
... 25/25 OK
$ bash scripts/linux/verify_phase6.sh --static-only
[p6] PASS  C1 disk 25 不变（25 个 WAL/Snapshot/HardState/SqlCommand/SQP5 文件 sha256） [files=25]
[p6] PASS  A2 ReplicaServer 公有声明 = 65 条（兼容 API = 61）
[p6] PASS  A3 公有声明逐字等于 public_api_61.txt 基线
[p6] PASS  S2 disk 25 / 61 API 不变量
[p6] static gate PASS
```

## 为什么这是安全的（与 doc33 §2 "只增不改格式" 对齐）

- 探针全部是 `nullptr` 默认的函数指针；生产装配方（`ReplicaBuilder` / `replicationd`）
  **永不设置**，因此字节布局/IO 顺序在无测试注入时与旧实现一致（发布顺序硬化本身就是
  "更严格顺序"，不新增/删除任何磁盘字段）。
- `snap-N.retired-*` 只在同一 index 重发布窗口短暂存在，且被 `Scan`/`LatestIndex`/`Load` 忽略；
  它是 rename 失败的**回滚保险**，不是正式代。
- 重基线在 doc31 §6.2 允许范围内：留旧值（`disk_format.sha256.before_c3`）+ 理由 + 逐行 diff。
