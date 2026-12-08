# T17 / B9：Windows `chunked_snapshot_test` 红测修复证据包

- 任务：T17 Windows B9（doc17 T17 / doc18 N7）
- 执行：`t17-windows-b9`，2026-11-27 09:48–10:11（UTC+8）
- 结论：**B9 已修复**。Windows `chunked_snapshot_test` 由 **1/5 通过（4 红）→ 5/5 全绿**；Linux 同测试 **6/6 全绿**（含 POSIX-only 集群用例）；Linux 行为/格式未变。

## 1. 根因（已实测确认）

`SnapshotStore::SaveFromFile`（`src/replication/snapshot_store.cpp`）在写完 `state.bin` 后，用 `std::fopen(state_out.c_str(), "rb")` 以**只读**句柄重开文件，再调用 `file::SyncFile`；Windows 分支的 `_commit`（底层 `FlushFileBuffers`）要求句柄具有写权限，对只读句柄返回 `EBADF`：

```
commit(wb)  : rc=0  errno=0 (No error)
commit(rb)  : rc=-1 errno=9 (Bad file descriptor)   <-- 失败根因
commit(r+b) : rc=0  errno=0 (No error)
```
（探针：`%TEMP%\t17_backup\probe_commit.c`，MinGW gcc 13.2 编译运行。）

因此最后一块 chunk 安装时 `SaveFromFile` 的 “cannot fsync state.bin” 失败路径被触发，4 个安装类用例全红，`CorruptChunkIsRejectedWithoutSideEffects` 不落盘所以能过——与 before 基线完全一致。

## 2. 修复（最小、Windows-only）

`src/replication/snapshot_store.cpp`（唯一源码改动，+8/−0 行）：

```cpp
  {
#if defined(_WIN32)
    // Windows 上 _commit/FlushFileBuffers 要求句柄可写，对 "rb" 只读句柄会返回 EBADF；
    // 这里用可写句柄重开再同步。Linux 分支保持 "rb" 原样（fsync 对只读 fd 合法，语义等价）。
    std::FILE *state_file = std::fopen(state_out.c_str(), "r+b");
#else
    std::FILE *state_file = std::fopen(state_out.c_str(), "rb");
#endif
    const bool synced = state_file != nullptr && file::SyncFile(state_file);
```

- 不改变 SnapshotStore 目录 / MANIFEST 格式 / 文件名。
- Linux 分支源码与行为不变：补丁只影响 `#if defined(_WIN32)` 分支，Linux 预处理器输出与原文件一致；WSL 上该文件仅重编 1 个 TU，最终构建 `ninja: no work to do.`，测试全绿。
- `src/replication/file_util.cpp` **未改动**（SHA 与备份一致）；`src/include/replication/file_util.h` 未动。

| 文件 | before SHA256 | after SHA256 |
|---|---|---|
| `src/replication/snapshot_store.cpp` | `7f1dfc741b0b0fff1e51d494ed9281520df46597951ae7f7c0bbfc90f73ea4ec` | `43ee27c0322769dbe59d52a69083ce244e8813d08f5ea8a9ae847bb75614f55d` |
| `src/replication/file_util.cpp` | `7f64fd55d7ff30183ae658c7316ce10b2d91f52e0aadaddcba37fc24713baeeb` | （未改）`7f64fd55…` |

- 回滚备份：`%TEMP%\t17_backup\snapshot_store.cpp.bak`、`%TEMP%\t17_backup\file_util.cpp.bak`（内容与 R0b 基线一致）。
- 补丁：`artifacts/ci/b9/b9.patch`（LF 归一化，`patch -p1` 对 before 文件 dry-run/apply 均通过，应用后与工作区文件逐字节一致）。

## 3. 验证方法（与 t02-windows 错峰，全程不碰共享 `build/`）

T02-Windows 要求构建/测试期间冻结源码树，且同时 T04 正在改 4 个别的文件（`snapshot_service.*`、`tcp_transport.*`）。为拿到纯净证据：

- **Windows**：私有冻结源树 `%TEMP%\t17_frozen_src` = R0b 基线（175 个 `src/test/tools` 文件逐个 `sha256sum -c` OK）+ 仅 B9 补丁；独立构建 `%TEMP%\t17_frozen_build`（MinGW g++ 13.2 / Ninja / RelWithDebInfo，参数与 `build/` CMakeCache 一致：`-DCMAKE_CXX_STANDARD_LIBRARIES=-lstdc++ -lstdc++fs` 等）。
- **Linux（WSL）**：独立源树 `/home/administrator/t17-src`（复制自 08:53 冻结的 `/home/administrator/bustub`，未动 canonical 树与 `build-linux/`）+ 独立构建 `/home/administrator/t17-build`；测试前 `TMPDIR=/home/administrator/t17_linux_tmp`。
- **测试隔离**：Windows 测试全程 `TMP=TEMP=%TEMP%\t17_test_tmp`（避免与 T02 的 `%TEMP%/bustub_*_test` 固定路径跨进程互踩；T02 已独立复现该冲突机制）。
- 所有测试单进程串行执行；构建日志与测试日志见本目录。

## 4. 结果

### Windows（冻结基线 + 同一构建目录 A/B/C 对照，隔离 TMP/TEMP）

| 阶段 | 源文件 SHA256 | `chunked_snapshot_test` |
|---|---|---|
| A 打补丁 | `43ee27c0…`（B9 修复） | **5/5 PASSED**（3495 ms） |
| B 换回原文件 | `7f1dfc74…`（修复前） | 1 passed / **4 FAILED**（InstallsInChunks / OutOfOrder / ReinstallWhenAlreadyCaughtUp / ContinuesAppending，与 T02 before 基线一致） |
| C 恢复补丁 | `43ee27c0…` | **5/5 PASSED**（3372 ms，稳定性复核） |

Windows 其余 T17 验收 target（补丁后，隔离 TEMP）：
- `snapshot_state_test`：**10/10 PASSED**
- `compaction_test`：**4/4 PASSED**
- `crash_matrix_test`：**0 tests / 0 failed**（POSIX-only，整文件 `#if !defined(_WIN32)` skip，符合预期）

> 注：T02-Windows 报告的 `snapshot_state_test` flake（`cannot publish snapshot generation` / `另一个程序正在使用此文件`）已确认为**多进程共用固定 `%TEMP%/bustub_snapshot_state_test`** 的环境竞争（两实例并发实验可复现）；本证据中隔离 TEMP 后 10/10 全绿。T02 另观测到唯一 TEMP 下仍有 3–7% 残余红，属 Windows 文件锁/rename flake（与 B9 无关，未改 Save 语义）；建议 lead 决策是否在 `SnapshotStore::Save` 发布路径（`std::filesystem::rename`）补充 error_code 日志/重试，本次未改。

### Linux / WSL（独立构建，补丁源文件 SHA 与工作区一致，隔离 TMPDIR）

| target | 结果 |
|---|---|
| `chunked_snapshot_test` | **6/6 PASSED**（5 个单机用例 + `ChunkedSnapshotClusterTest.LeaderSendsSnapshotToLaggingFollower`） |
| `snapshot_state_test` | **10/10 PASSED** |
| `compaction_test` | **4/4 PASSED** |
| `crash_matrix_test` | **4/4 PASSED** |

构建：`cmake --build /home/administrator/t17-build --target …` → `BUILD_RC=0`；验证源文件 `/home/administrator/t17-src/src/replication/snapshot_store.cpp` 与工作区交付文件 SHA256 同为 `43ee27c0…`。

## 5. 文件清单

| 文件 | 说明 |
|---|---|
| `b9.patch` | 唯一源码补丁（unified diff, LF） |
| `SHA256.txt` | before/after 源文件、备份文件、补丁哈希 |
| `windows_chunked_before.log` | Windows 修复前：1 passed / 4 failed |
| `windows_chunked_after.log` | Windows 修复后：5/5 PASSED |
| `windows_chunked_after_final.log` | Windows 恢复补丁后复跑：5/5 PASSED |
| `windows_snapshot_state_after.log` | Windows 10/10 |
| `windows_compaction_after.log` | Windows 4/4 |
| `windows_crash_matrix_after.log` | Windows 0 tests（POSIX-only skip） |
| `windows_build_and_env.txt` | Windows 构建 RC、A/B/C 阶段哈希与隔离 TMP 设置 |
| `linux_*_after.log` | WSL 四个 target 的最终日志（chunked 6/6 等） |
| `linux_final_run_env.log` | WSL 运行环境（TMPDIR）与源文件哈希一致性 |

## 6. 复现命令（摘要）

```powershell
# Windows（隔离构建；不要动共享 build/）
cmake -S %TEMP%\t17_frozen_src -B %TEMP%\t17_frozen_build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo `
  -DCMAKE_C_COMPILER=C:/mingw/mingw-w64-gcc-13.2-stable-r40/bin/gcc.exe `
  -DCMAKE_CXX_COMPILER=C:/mingw/mingw-w64-gcc-13.2-stable-r40/bin/g++.exe `
  "-DCMAKE_CXX_STANDARD_LIBRARIES=-lstdc++ -lstdc++fs" `
  "-DCMAKE_EXE_LINKER_FLAGS=-LC:/mingw/mingw-w64-gcc-13.2-stable-r40/lib"
cmake --build %TEMP%\t17_frozen_build -j6 --target chunked_snapshot_test snapshot_state_test compaction_test crash_matrix_test
$env:TMP = "$env:TEMP\t17_test_tmp"; $env:TEMP = $env:TMP
%TEMP%\t17_frozen_build\test\chunked_snapshot_test.exe      # 5/5 PASSED
```

```bash
# WSL
cmake -S /home/administrator/t17-src -B /home/administrator/t17-build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build /home/administrator/t17-build -j6 --target chunked_snapshot_test snapshot_state_test compaction_test crash_matrix_test
TMPDIR=/home/administrator/t17_linux_tmp /home/administrator/t17-build/test/chunked_snapshot_test   # 6/6 PASSED
```
