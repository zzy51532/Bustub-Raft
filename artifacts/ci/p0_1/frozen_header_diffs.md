# P0-1（`docs/整合/37` §2 / doc35 R35-14）：disk-25 里 2 个文件的冻结哈希重基线证据

生成时间：2026-11-29 21:35（UTC+8）
改动主题：`WalLog::Reset` / `TruncateBefore` / `RewindTo` 的「删旧段失败不得静默忽略」硬化
对比基准：`%TEMP%\p0_wal_backup`（本次改动前的工作区快照，含 `SHA256SUMS`；改动前副本留档在
`artifacts/ci/p0_1/before/`）
完整逐行 diff：`artifacts/ci/p0_1/logs/diff_wal_log_h.log`、`artifacts/ci/p0_1/logs/diff_wal_log_cpp.log`
哈希校验：`artifacts/ci/p0_1/logs/disk_format_check.log`（25/25 OK）
旧哈希清单：`artifacts/ci/p0_1/disk_format.sha256.before_p0_1`

## 结论

只改了以下 2 个 "disk 25" 文件，且**全部是错误处理/测试钩子，不改变任何落盘字节布局**：

| 文件 | 改动性质 | 是否改落盘字节格式 |
|---|---|---|
| `src/include/replication/wal_log.h` | 新增 `SetTestRemoveFailureHook`（默认 `nullptr` 的删除失败注入探针，生产装配方永不设置）+ 私有 `RemoveSegmentFile()` 声明 + 默认 `nullptr` 的函数指针成员 | **否**：`Segment` 结构、段文件名规则、段头 20B、记录编码（24B 头 + payload + CRC32）、`CURRENT` manifest 文本格式全部未动 |
| `src/replication/wal_log.cpp` | `Reset()` / `TruncateBefore()` / `RewindTo()` 里 3 处 `std::filesystem::remove(..., ignored)` 改为统一走 `RemoveSegmentFile()`：复用 `filesystem_retry` 的有限重试（Windows 5 次退避；POSIX 单次），仍失败则返回 `false + error` 并打 `wal_segment_remove_failed` 事件；`Reset()` 在**旧段全部删干净之前不再创建新段**。新增 `#include "replication/filesystem_retry.h"` | **否**：只改"删除旧段文件"的失败语义；`CreateSegment` / `AppendBatch` / `SaveManifest` / `ScanDirectory` / `ScanSegmentFile` / `TruncateSegmentTo` 的写盘代码与字节布局一行未动 |

> 语义要点：`Reset()` 原先在删除失败后仍 `CreateSegment(base+1)`，磁盘上会出现"旧段 +
> 新段"并存 → 下次恢复 `ValidateSegmentChain()` 判 `wal hole` 并拒绝启动（二次重启也起不来）。
> 新契约：**旧段全删干净才建新段**；任一旧段删不掉 → `Reset` 返回 false，调用方
> （`RaftNode::RecoverFromWal` 的 rebase 分支 / 快照安装）已经会 FENCE/拒绝安装。

## sha256（旧 → 新）

```text
src/include/replication/wal_log.h
  旧 623676aeaeb6c7d6f2bd80aecaeef1927122de7d86cee599f8efd716a532337a
  新 c3f89d403b97bde5b6c20277696664d96f92cfac8ece20c6c2b3fefee5fe8d39

src/replication/wal_log.cpp
  旧 277898a703e8a2c12cafec4d430f36f6ecb5bd0a65ac0c02c0580434b30aa81b
  新 d812d1fca03937abfa7716a60ff1c2fcc8d85a7fa95b6d12a0c993a4fc07a349
```

> 旧值 = 改动前文件哈希（与 manifest 原有值逐字一致，`artifacts/ci/p0_1/before/` 可复算）；
> 新值 = 当前工作区哈希（`sha256sum` 复算，`disk_format_check.log` 25/25 OK）。

## 其余 23 个 disk-25 文件哈希未变

`artifacts/ci/p0_1/logs/disk_format_manifest_diff.log` 显示 manifest 只改了上面 2 行哈希
（另加 5 行 P0-1 说明注释）；其余 23 行逐字未变，`sha256sum -c` 25/25 OK。

`bash scripts/linux/verify_phase6.sh --static-only` → **static gate PASS**
（C1 disk 25 files=25、A2 65/61、A3 逐字、S4、S5 全 PASS；日志
`artifacts/p0_1_p0_3/static_gate_after_rebaseline.log`）。

## 关键 diff 摘录

### `wal_log.cpp`：Reset 不再"删不掉也继续建新段"

```diff
-auto WalLog::Reset(std::string *error) -> bool {
-  CloseActive();
-  for (const auto &segment : segments_) {
-    std::error_code ignored;
-    std::filesystem::remove(segment.path, ignored);
-  }
+auto WalLog::Reset(std::string *error) -> bool {
+  CloseActive();
+  // 方向一 P0-1：先把旧段**全部**删干净，再创建新段。任何一个旧段删不掉都直接返回失败：
+  // 绝不继续 CreateSegment（那会在磁盘上留下"旧段 + 新段"的 wal hole）……
+  for (const auto &segment : segments_) {
+    if (!RemoveSegmentFile(segment.path, "reset", error)) {
+      return false;
+    }
+  }
   segments_.clear();
```

新增统一删除入口（Rest/Truncate/Rewind 三处共用）：

```cpp
auto WalLog::RemoveSegmentFile(const std::string &path, const char *operation, std::string *error) -> bool {
  if (test_remove_failure_hook_ != nullptr && test_remove_failure_hook_(path)) { ... return false; }
  std::error_code remove_error;
  if (file::RemoveAllWithRetry(std::filesystem::path(path), &remove_error)) {
    return true;
  }
  const std::string reason = "cannot remove wal segment during " + std::string(operation) + ": " + path + ": " +
                             remove_error.message();
  if (error != nullptr) { *error = reason; }
  Logger::Event(LogLevel::kError, "wal_segment_remove_failed",
                {{"operation", operation}, {"segment", path}, {"error", remove_error.message()}});
  return false;
}
```

### `wal_log.h`：只加默认 nullptr 的探针与私有声明

```diff
+  void SetTestRemoveFailureHook(bool (*hook)(const std::string &path)) { test_remove_failure_hook_ = hook; }
...
+  auto RemoveSegmentFile(const std::string &path, const char *operation, std::string *error) -> bool;
...
+  bool (*test_remove_failure_hook_)(const std::string &path){nullptr};
```

## 为什么不是 disk 字节格式变更

- 被改动的 3 处代码全部在"删除**整个段文件**"的路径上，不写任何字节；
- 一切写盘路径（段头写入、记录编码、manifest 生成、torn-tail 截断）的代码与常量均未出现在
  `logs/diff_wal_log_cpp.log` 中；
- `disk 25` 语义 = 25 个文件的 sha256 冻结（防止写盘格式漂移）；本次按 doc31 §6.2 先例做
  **可审计重基线**：旧/新哈希、理由、逐行 diff 全部留档，其余 23 个文件哈希逐字节未变。
- 61 API：`ReplicaServer` 公有声明 65 条 / 兼容 API 61 条逐字未变（gate A2/A3 PASS）。
  `WalLog` 是内部接口（不在 61 API 冻结面），新增 `SetTestRemoveFailureHook` 与既有
  `SetTestResetHook` 同属"默认 nullptr、生产零行为"测试探针模式。
