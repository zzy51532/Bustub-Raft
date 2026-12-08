# 方向一 C2：frozen disk-25 里仅 wal_writer.h/.cpp 的重基线证据

生成时间：2026-11-28T16:53:00Z（UTC）
对比基准：%TEMP%\dir1_c2_backup\files（C2 改动之前的工作区）

只改了 wal_writer 的两个文件：新增 **默认 nullptr 的测试 IO 钩子**、Loop 异常兜底、
以及 Append 的契约注释。**没有改 WalRecord/WAL 段文件/快照/HardState 的任何字节布局**，
也没有改任何落盘路径的编码/顺序（write→fsync 语义不变）；WalStorage 接口与实现未改。

## sha256（旧 → 新）

src/include/replication/wal_writer.h
  旧 0b1ce9b43f6f34c4276a69af7ed929c8b04b7b6c6818f61f0e3c7f54da968962
  新 a30b15ed2a18cd3c57f811870155ea831c3a9a8a6e8c2713765db8ae65314d7d

src/replication/wal_writer.cpp
  旧 ad8d1cb9ab308f72eb44b15a4afe37bc47d26d7780e93d579d0460b073ef6bec
  新 7fe296bba8caa6178a7f10ff981c0bdb42ad47d4a9fb2ee1b055dbbed34f2b4b

## 逐行 diff（unified）

### src/include/replication/wal_writer.h
```diff
--- C:\Users\ADMINI~1\AppData\Local\Temp/dir1_c2_backup/files/src/include/replication/wal_writer.h	2026-11-28 16:56:01.817610000 +0800
+++ src/include/replication/wal_writer.h	2026-11-29 00:37:48.638730400 +0800
@@ -1,3 +63,16 @@
   void Stop();
 
   /** 提交一条记录，阻塞到它（及其之前的所有记录）落盘完成。 */
+  /**
+   * 提交一条记录，**阻塞到它（及其之前的所有记录）write+fsync 完成**。
+   *
+   * 方向一 W1/W2 契约（docs/整合/32 §3.1 W2）：
+   *   - 返回 true ⇒ 该记录已经物理写入并被 fsync 持久化；调用方可以据此推进
+   *     `persisted_index_` 或回 ACK；
+   *   - 返回 false ⇒ 没有任何"已落盘"的保证（可能是组提交批次失败 / writer 停止 /
+   *     磁盘 IO 异常），调用方**不得 ACK**，必须回滚内存副作用；
+   *   - `error`（非空时）带失败原因；语义与旧实现完全兼容（签名/阻塞语义不变）。
+   */
@@ -73,6 +83,17 @@
 
   /** 清空并重写整份日志（安装快照）：先 Reset 文件，再一次性写入 entries。 */
   auto ResetAndAppend(const std::vector<WalEntry> &entries, std::string *error) -> bool;
+
+  // ── 方向一 C2/C5：IO 线程崩溃点探针（仅测试；默认 nullptr 生产零行为变化）────
+  /**
+   * P-2 崩溃点探针：批次已出队、**尚未开始任何 write+fsync** 时在 IO 线程调用。
+   *
+   * 生产代码不能 include test/support/crash_point.h；测试侧把回调实现成
+   * `crash_point::Hit(CrashPointId::kP2)` 之类（或时序记录）。回调只允许记录/崩溃，
+   * 不得重入 WalWriter / RaftNode。默认 nullptr ⇒ 不产生任何行为差异。
+   */
+  using IoTestHook = void (*)();
+  void SetIoTestHook(IoTestHook hook);
 
   /**
    * 安装快照版：Reset 之前先把基准下标挪到 `base_index`，
@@ -122,6 +143,13 @@
     std::size_t rewind_records{0};
     bool done{false};
     bool ok{true};
+    /**
+     * 方向一 C2：IO 循环是否已经处理过本任务（成功或失败都会置 true）。
+     *
+     * 用于 Loop 的异常兜底：批次处理中途抛异常时，只有未处理的任务才能被标成失败，
+     * 已成功的任务保持 ok=true（它们的记录确实已经落盘）。
+     */
+    bool processed{false};
     std::string error;
   };
 
@@ -153,6 +181,8 @@
   std::atomic<bool> stop_{false};
   std::atomic<bool> running_{false};
   std::atomic<std::uint64_t> appended_records_{0};
+  /** 方向一 C2：P-2 崩溃点探针（默认 nullptr；SetIoTestHook 可在 Start 前后调用）。 */
+  std::atomic<IoTestHook> io_test_hook_{nullptr};
 
   // ── Phase 7 P2a：WAL 时间线 sidecar（旁路；不参与 WAL 格式/提交语义）──────────
   /** 时间线对象（Builder 创建时与 metrics gauge 共享；空 = 关闭）。 */
```

### src/replication/wal_writer.cpp
```diff
--- C:\Users\ADMINI~1\AppData\Local\Temp/dir1_c2_backup/files/src/replication/wal_writer.cpp	2026-11-28 16:57:20.711134700 +0800
+++ src/replication/wal_writer.cpp	2026-11-29 00:38:33.747492600 +0800
@@ -1,3 +13,7 @@
 #include "replication/wal_writer.h"
 
 #include <chrono>  // NOLINT
+#include <exception>
@@ -201,6 +202,8 @@
 }
 
 auto WalWriter::FsyncCount() const -> std::uint64_t { return file_ == nullptr ? 0 : file_->FsyncCount(); }
+
+void WalWriter::SetIoTestHook(IoTestHook hook) { io_test_hook_.store(hook, std::memory_order_relaxed); }
 
 // ────────────────────────────────────────────────────────────────────────────
 // Phase 7 P2a：WAL 时间线 sidecar（纯旁路）
@@ -348,7 +351,14 @@
     }
 
     std::string failure;
-    {
+    try {
       std::scoped_lock io(io_mutex_);
+      // 方向一 C2/C5：P-2 崩溃点探针——批次已出队、尚无任何物理 write+fsync。
+      // 默认 nullptr（生产零行为变化）；在 io 临界区内调用、不持有 mutex_，
+      // 回调只允许记录/崩溃，不得重入 writer。
+      if (const auto hook = io_test_hook_.load(std::memory_order_relaxed); hook != nullptr) {
+        hook();
+      }
       bool has_rewind = false;
       for (const auto &task : batch) {
@@ -376,6 +385,7 @@
           if (!ok) {
             task->error = failure;
           }
+          task->processed = true;
         }
         if (ok) {
           appended_records_ += merged.size();
@@ -387,6 +397,7 @@
           if (!failure.empty()) {
             task->ok = false;
             task->error = failure;
+            task->processed = true;
             continue;
           }
           if (task->reset) {
@@ -431,6 +442,31 @@
           if (!task->ok) {
             failure = task->error;
           }
+          // 到这里本任务已处理完（成功或失败）；若异常发生在中途则保持 false，
+          // 由外层 catch 统一标失败，避免"Reset 成功但 append 抛异常"被当成成功。
+          task->processed = true;
         }
       }
+    } catch (const std::exception &e) {
+      // 方向一 C2：Loop 异常路径审计——异常绝不能穿出 IO 线程（会 std::terminate），
+      // 必须转成"本批任务失败 + 唤醒等待者"。已处理成功的任务保持自己的结果。
+      failure = std::string("wal io exception: ") + e.what();
+      Logger::Event(LogLevel::kError, "wal_io_exception", {{"error", e.what()}});
+    } catch (...) {
+      failure = "wal io exception: unknown";
+      Logger::Event(LogLevel::kError, "wal_io_exception", {{"error", "unknown"}});
     }
 
     {
       std::scoped_lock lock(mutex_);
       for (auto &task : batch) {
+        // 异常兜底：没被处理过的任务一律标失败（绝不能让调用方永久阻塞或误以为成功）；
+        // 已处理过的任务保留自己的 ok/error。
+        if (!task->processed) {
+          task->ok = false;
+          task->error = failure.empty() ? "wal io loop aborted" : failure;
+          task->processed = true;
+        }
```
