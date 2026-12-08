# 方向一 C4（恢复确定性）：frozen disk-25 里 4 文件的重基线证据

生成时间：2026-11-29T02:47Z（UTC）
对比基准：`%TEMP%\dir1_c4_backup`（本次改动之前的工作区；87 文件 + `SHA256SUMS`）
完整逐行 diff：`logs/source_diff_vs_backup.log`；哈希校验：`logs/disk_format_check.log`（25/25 OK）

## 结论

只改了以下 4 个"disk 25"文件的**代码/头文件**（落盘字节布局逐字节不变）：

| 文件 | 改动性质 | 是否改落盘字节格式 |
|---|---|---|
| `src/include/replication/wal_log.h` | 新增 `WalRecoveryDiagnostics` 结构 + `LastRecoveryDiagnostics()` 访问器 + `ValidateSegmentChain` / `ValidateSegmentLayout` / `FailRecovery` 私有声明 + 一个诊断字段 | **否**（未改 `Segment` 结构、段文件头 20B、记录编码 24B+payload+CRC、`CURRENT` manifest 文本格式） |
| `src/replication/wal_log.cpp` | ① `ScanDirectory` 增加**段头 CRC 校验**（头里本来就写入了 CRC，此前只读未校验）；② `Open` 增加段链校验（相邻段 `next.start == prev.start + prev.records`，缺段/空洞 → FENCE）；③ `Recover` 增加"从 base+1 起逐条下标连续"校验（缺段/首段缺失 → FENCE）；④ `ScanSegmentFile` 的**尾部截断**（torn tail / 记录 CRC 错）现在计入诊断并打 `wal_torn_tail` 事件 | **否**（段头/记录/MANIFEST 的字节布局与取值规则不变；截断仍只发生在最后一段的最末尾） |
| `src/include/replication/snapshot_store.h` | 新增 `SnapshotSelection` 结构 + `SelectLatestValid()` 公有声明 + `ParseManifest` / `ValidateGeneration` 私有声明 | **否**（未改 MANIFEST 版本/字段、`state.bin` 内容、目录命名规则 `snap-<index>`） |
| `src/replication/snapshot_store.cpp` | `ReadGeneration` 的 MANIFEST 解析抽成 `ParseManifest`（解析规则逐字保留，供两条路径共用）；新增 `ValidateGeneration`（流式 CRC32）与 `SelectLatestValid`（恢复时选最新**完整**代，损坏回退上一代）；`Load` 语义不变（生成/发送路径不降级） | **否**（MANIFEST 字段/CRC、`state.bin` 字节、正式代目录名全部不变；README/`Save` 发布顺序不变） |

> 说明：**段头 CRC 校验**与**段链/空洞校验**不是在磁盘上新增字段，而是把 WAL 段头/段名里
> 已经存在的信息用起来（`CreateSegment` 一直写 `Crc32(header[0..15])` 到 offset 16，但
> `ScanDirectory` 此前没校验）。缺段 FENCE 是 docs/整合/34 §8 "WAL 中段损坏 → 拒绝启动"
> 的同族规则（缺段比中段损坏更严重）。

## sha256（旧 → 新）

```text
src/include/replication/wal_log.h
  旧 fd94cd779beaabe00ac2d3cd88b1ef851c5049a6499b2db60cbfaeafa4a31114
  新 623676aeaeb6c7d6f2bd80aecaeef1927122de7d86cee599f8efd716a532337a

src/replication/wal_log.cpp
  旧 1dabc5e2fe552a9c1dd7ca7d88d6b6b1f0b591da86a5d0f16215c6736ba32a88
  新 277898a703e8a2c12cafec4d430f36f6ecb5bd0a65ac0c02c0580434b30aa81b

src/include/replication/snapshot_store.h
  旧 439471638c5d496b8f7cc3cd14a35818e5fe6e90ef8b4459e4098afb85491efd
  新 03731e599c685868bdce0012194d5fab9e74ba364e5dbf8b8ae4bba7235cab28

src/replication/snapshot_store.cpp
  旧 1ccefaa8552df1e22c6a7d2c5a2524e1d61baf1dbd64c248e8fb1ebf7786e70b
  新 b21c5b6f482b0226ae06534ef582dd20030e66099241bbc4c9b658062d033125
```

其余 **21 个 disk-25 文件哈希未变**（`sha256sum -c artifacts/ci/p5_s1_baseline/disk_format.sha256`
→ 25/25 OK）。重基线前的完整旧值留档：`artifacts/ci/dir1_c4/disk_format.sha256.before_c4`。

## 不在 disk-25、但本阶段改动的文件（无落盘格式影响）

| 文件 | 改动 | 说明 |
|---|---|---|
| `src/include/replication/raft_node.h` | 新增 `RecoveryDiagnostics` 结构 + `RecoverFromWal` 契约注释 + `RecoveryDiag()` 访问器 + 私有 `FailRecovery/FinishRecovery` 声明 | `RaftNode` 是内部接口（不在 61 API 冻结面；`ReplicaServer` 公有声明未变） |
| `src/replication/raft_node.cpp` | `RecoverFromWal` 按"统一恢复顺序"重写并逐步 fail-fast；新增 HST1 加载/term 不回退校验、WAL 尾部 term 单调校验、快照回退诊断 | 不改 wire/disk 字节；入口签名 `bool RecoverFromWal(std::string*)` 不变 |
| `src/include/replication/crc32.h` | `Crc32(data,len)` 拆成 `Crc32Init/Crc32Update/Crc32Final`（返回值逐位相同），供快照 `state.bin` **流式**校验复用 | 纯 inline 数学函数；不在 disk-25；不落盘 |
| `src/bustub_replica/replica_builder.cpp` | 仅注释：说明 `RecoverFromWal` 内含 HST1 加载，Builder 随后的 `LoadHardState` 是幂等重读 | 代码路径不变 |
| `test/recovery/recovery_determinism_test.cpp` | 新增测试（7 用例） | 新文件，不参与 disk-25 / 61 API |

## 关键 diff 摘录（完整版见 `logs/source_diff_vs_backup.log`）

### `wal_log.cpp`：段头 CRC + 段链/空洞校验（不改任何写盘路径）

```diff
@@ WalLog::ScanDirectory
     if (GetU32(header, 0) != kSegmentMagic || static_cast<uint8_t>(header[4]) != kSegmentVersion) {
       *error = "bad segment header: " + path; return false;
     }
+    // 段头自带 CRC（前 16 字节）。段头损坏 = 段起始下标不可信，不能猜，直接拒绝启动。
+    if (Crc32(header, 16) != GetU32(header, 16)) {
+      *error = "segment header crc mismatch: " + path; return false;
+    }
@@ WalLog::Open
   if (!ScanDirectory(error)) { return false; }
+  // 段链校验：next.start == prev.start + prev.records（缺段/空洞 → FENCE）
+  if (!ValidateSegmentChain(error)) {
+    return FailRecovery(error->empty() ? "wal layout invalid" : *error, error);
+  }
```

### `wal_log.cpp`：记录 CRC 错/torn tail 截断到前一条并记录

```diff
@@ WalLog::ScanSegmentFile
   if (truncated) {
     if (!allow_truncate) { ... "corrupt segment" ... return false; }
-    if (TruncateFile(file, offset)) { std::fflush(file); SyncFile(file); }
+    const auto old_size = std::filesystem::file_size(segment.path, size_error);
+    if (TruncateFile(file, offset)) {
+      std::fflush(file); SyncFile(file);
+      if (!size_error && old_size > offset) {
+        recovery_diag_.truncated_bytes += old_size - offset;
+        recovery_diag_.truncated_segments++;
+        Logger::Event(LogLevel::kWarn, "wal_torn_tail",
+                      {{"segment", segment.path}, {"records", std::to_string(count)},
+                       {"dropped_bytes", std::to_string(dropped)}});
+      }
+    }
   }
```

### `snapshot_store.cpp`：恢复专用"选最新完整代（损坏回退上一代）"

```cpp
// SelectLatestValid：从新到旧逐代 ValidateGeneration（MANIFEST 字段 + state.bin 尺寸 +
// 流式 CRC32）；第一代通过即胜出，并把 generations_rejected 回填给恢复诊断。
auto SnapshotStore::SelectLatestValid(SnapshotSelection *selection, std::string *error) const -> bool {
  std::scoped_lock lock(latch_);
  const auto generations = Scan();
  ...
  for (auto it = generations.rbegin(); it != generations.rend(); ++it) {
    if (ValidateGeneration(*it, &index, &term, &state_path, &generation_error)) { ... return true; }
    last_error = "rejected snapshot generation snap-" + ... + ": " + generation_error;
  }
  ...
}
```

`Load()` 仍保持"只认最新一代、坏了就报错"（快照生成/发送路径不允许静默降级），恢复路径单独
走 `SelectLatestValid()`——这是本阶段唯一的行为变化，且方向是"允许合法降级 + 记录 + 全坏 FENCE"。

### `raft_node.cpp`：`RecoverFromWal` 固定顺序（步骤号对应注释）

```text
步骤 0  WAL/CURRENT（装配方已 Open；段头 CRC/段链校验在 WalLog）
步骤 1  选最新完整快照代（MANIFEST+尺寸+CRC32；失败回退上一代；全坏 → snapshot_fence）
步骤 2  状态机 Restore（RestoreFromFile 优先；失败退回整份读入；状态机拒绝 → FENCE）
步骤 3  从 snapshot base+1 扫 WAL（torn tail 截断由 WalLog 完成；缺段/空洞 → wal_fence）
步骤 4  校验下标连续 / 尾部 term 单调不减 / 首条 term ≥ base_term（回退 → term_fence）
步骤 5  重放：内存日志 = base + 尾部
步骤 6  commit_index_ = last_applied_ = base（都不持久化；尾部不提前 apply）
步骤 7  加载 HST1 并校验 hard_state.term ≥ 快照/尾部最大 term（回退 → term_fence）
步骤 8  启动 WalWriter（恢复完成之后，避免与恢复并发访问同一文件）
```

## 证据与复跑

```bash
# 1) 编译并跑 5 个要求 target + 回归矩阵（日志落 artifacts/ci/dir1_c4/logs/）
bash artifacts/ci/dir1_c4/run_c4_recovery_tests.sh --regression

# 2) disk-25 未变（重基线后）
sha256sum -c artifacts/ci/p5_s1_baseline/disk_format.sha256

# 3) 静态门禁（61 API / disk / wire）
bash scripts/linux/verify_phase6.sh --static-only
```
