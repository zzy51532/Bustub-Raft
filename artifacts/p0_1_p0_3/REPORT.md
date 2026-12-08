# P0-1 + P0-3 完成报告（按 `docs/整合/37`）

- 执行者：p0-wal-windows（subagent）
- 时间：2026-11-29 21:11–21:40（UTC+8）
- 工作目录：`C:\Users\Administrator\Desktop\bustub-master`
- 范围：**P0-1**（`WalLog::Reset` 删除失败被静默忽略）+ **P0-3**（Windows 5 个平台失败中的 4 个测试侧
  + `install_atomicity_test` 产品缺口验证）
- 不变式：**不改 wire 字节格式、不改 disk 字节格式、不改 61 API**（见 §7 证据）
- 备份：`%TEMP%\p0_wal_backup\`（改动前 `src/replication`、`src/include/replication`、`test/recovery`、
  `test/replica`、`test/support` 关键文件 + `SHA256SUMS` + `README.md`；`sha256sum -c` 通过）

## 0. 结论

| 项 | 结果 |
|---|---|
| P0-1 产品修复 | ✅ `Reset/TruncateBefore/RewindTo` 删旧段失败不再静默忽略：`filesystem_retry` 有限重试 → 仍失败返回 `false+error` → 调用方 FENCE/拒绝安装；`Reset` 在旧段删干净前**不创建新段**（杜绝 `wal hole`） |
| P0-1 测试 | ✅ 新增 5 个用例（删除失败注入 / 恢复 rebase FENCE / 平台真实删不掉 / 回收删段失败 / 回退删段失败），Windows+Linux 各 3 轮全绿 |
| P0-3 `wal_timeline_test.PathForWalDir` | ✅ 期望值改用 `std::filesystem` 拼接 + `_WIN32` 分隔符分支 |
| P0-3 `object_store_test.LocalStoreRejectsUnusableRoot` | ✅ 加 `_WIN32` 平台断言（Windows 把 ENOTDIR 等价错误报成 `ERROR_PATH_NOT_FOUND` → not-found 语义），POSIX 断言原样保留 |
| P0-3 `object_store_test.ParseRejectsUnsafeUriShapes` | ✅ `file:///C:/` 在 Windows 合法（`MakeObjectStore` 必须成功），POSIX 仍必须拒绝 |
| P0-3 `crash_matrix_smoke_test.FaultyFsInjectsFiniteFailures` | ✅ `test/support/faulty_fs.h` Windows `_commit` 改用**可写**句柄（`_O_RDWR`） |
| P0-3 `install_atomicity_test.InstallBaseFailureFencesNodeUntilRestart` | ✅ 测试按真实重启语义释放旧 WAL 句柄 + 随 P0-1 验证；Windows 3 轮 3/3 通过（另做 `--gtest_repeat=3` 聚焦 3/3） |
| 构建/运行 | ✅ Windows `build/`（MinGW）5 target 3 轮全 rc=0；WSL `build-linux` 5 target 3 轮全 rc=0 |
| 静态门禁 | ✅ `verify_phase6.sh --static-only` PASS（disk-25 25/25、61 API 65/61 逐字、S4/S5） |

**无阻塞项，无回退。**

## 1. P0-1 产品修复（src/**）

改动文件：`src/include/replication/wal_log.h`、`src/replication/wal_log.cpp`

1. 新增私有 `WalLog::RemoveSegmentFile(path, operation, error)`：统一删段入口。
   - 检查 `test_remove_failure_hook_`（默认 `nullptr`，生产不设置）做跨平台确定性删除失败注入；
   - 真实删除复用 `file::RemoveAllWithRetry`（`filesystem_retry`）：**Windows 最多 5 次、
     10/20/30/40ms 递增退避；POSIX 保持单次调用语义**（与既有 `RenameWithRetry` 同策略）；
   - 仍失败 → `*error = "cannot remove wal segment during <op>: <path>: <os message>"`，
     打 `wal_segment_remove_failed` 错误事件，返回 `false`。
2. `WalLog::Reset`：删除循环检查每一次删除结果；**任一失败立即返回 false，不创建新段、
   不清空内存段表**。（旧实现 `std::filesystem::remove(..., ignored)` 丢弃 error_code，Windows 上
   旧段被占用删不掉仍会建 `base+1` 新段 → 二次重启 `wal hole`。）
3. 同族隐患一并收口（同一 helper）：
   - `TruncateBefore`：删旧段失败保持"base/manifest 不前移"并返回 false（原来检查了 error_code
     但没有重试；现在有重试+统一错误信息）；
   - `RewindTo`：回退时删"目标段之后的整段"原来**静默忽略**删除失败（同样会造成段链 hole），
     现在失败返回 false 交给调用方（`RaftNode` 已按 `ok=false` 记 `persist_errors` 并回滚内存日志）。
4. 调用方语义（未改代码，已存在）：`RaftNode::RecoverFromWal` 对 rebase 失败返回
   `wal_fence: cannot rebase wal to snapshot base: ...` → 拒绝启动；快照安装 `install_base`
   的 `Reset` 失败 → `install_fenced` + 拒绝服务直到重启。P0-1 只是让这些失败**真的能被看见**。

> 为什么 `Reset` 里先删干净再建新段：若删一半就建新段，磁盘上"旧段 + 新段"并存，恢复时
> `ValidateSegmentChain` 会判 `wal hole` 并 FENCE；"全删干净才建新段"保证失败后磁盘上最多
> 只剩旧段链的一个前缀（仍连续），重启可恢复。

## 2. P0-1 测试（新增 5 个用例，Windows+Linux）

`test/recovery/wal_log_test.cpp`：

| 用例 | 覆盖 |
|---|---|
| `WalLogTest.ResetReportsRemoveFailureAndCreatesNoNewSegment` | 注入第 1 段删除失败 → `Reset` false + error 含 `cannot remove wal segment during reset`；段数/目录文件不变；**不出现 `base+1` 新段**；解除注入后重试收敛（单段、`LastSegmentStart()==base+1`、`Recover` 无 hole） |
| `WalLogTest.ResetRemoveFailureDuringRecoveryFencesInsteadOfWalHole` | **真恢复窗口（doc34 I-4）**：快照 base=6 已发布、WAL 物理停在 1..5 → `RecoverFromWal` 必须 rebase；注入删段失败 → `ReplicaTestEnv.Build()` **false**（FENCE），error 含 `wal_fence` + `cannot remove wal segment`，**不创建新段**；随后"二次重启"（旧进程已退出）`Open+Recover` 旧段链成功（5 条、无 hole） |
| `WalLogTest.ResetFailsWhenOldSegmentIsReallyUndeletable` | **平台真实故障注入**（非探针）：Windows 用 `fopen` 占用的段句柄（无 `FILE_SHARE_DELETE` → sharing violation，`filesystem_retry` 5 次后失败）；POSIX 用只读父目录（EACCES，root 下 GTEST_SKIP）。解除后重试成功 |
| `WalLogTest.TruncateBeforeRemoveFailureKeepsBaseAndSegments` | 回收删旧段失败 → false + error；段数与 `BaseIndex()` 不前移；重试成功 |
| `WalLogTest.RewindToRemoveFailureIsReported` | 回退删后续段失败 → false + error；重试成功且 `Recover` 只剩保留前缀 |

`test/recovery/install_atomicity_test.cpp`：`InstallBaseFailureFencesNodeUntilRestart` 改为
"真实重启语义"——先把旧 `InstallRig` 放进作用域析构（释放 WAL 句柄），再构造 `restarted`/`again`。
理由：Windows 上 `fopen` 持有的旧段句柄会让新实例的恢复 rebase 删不掉旧段；这是测试造出的
"两进程同时打开同一 WAL 目录"假场景，不是产品要覆盖的路径。旧写法只在 Windows 误红（POSIX
unlink 对打开中的文件有效）。P0-1 另有专门用例验证"真删不掉时必须 FENCE 而不是静默 hole"。

## 3. P0-3 四个测试侧修复

| 文件 | 修复 |
|---|---|
| `test/replica/wal_timeline_test.cpp` | `PathForWalDir` 断言不再硬编码 `/`：期望值用 `TimelinePath()`（`std::filesystem::path` 拼接）；并加 `#if defined(_WIN32)` 显式断言 `wal\wal_timeline.jsonl` / POSIX `wal/wal_timeline.jsonl` |
| `test/replica/object_store_test.cpp` | `LocalStoreRejectsUnusableRoot`：Get/Exists/Delete 三段加 `_WIN32` 分支——Windows 上"路径中间一级是普通文件"是 `ERROR_PATH_NOT_FOUND`（映射 `errc::no_such_file_or_directory`），因此 Get=not-found、Exists=成功且 `*exists=false`、Delete=幂等成功；POSIX 的 ENOTDIR→io error 断言原样保留 |
| `test/replica/object_store_test.cpp` | `ParseRejectsUnsafeUriShapes`：`MakeObjectStore("file:///C:/Users/x")` 按平台断言——Windows 必须非空（盘符绝对路径合法）、POSIX 必须 nullptr + error 非空；纯解析层断言两平台一致（`ParseObjectStoreUri` 成功、root 规范化 `C:/Users/x`） |
| `test/support/faulty_fs.h` | Windows `Fsync()` 打开句柄从 `_O_RDONLY` 改为 `_O_RDWR`：`_commit`（FlushFileBuffers）要求写权限，只读句柄必然失败，导致"注入一次 fsync 失败后下一次应成功"在 Windows 误红（Linux `fsync` 只读 fd 合法） |

## 4. 构建与测试证据

构建命令：
- Windows（MinGW `build/`，ninja 1.12.1）：
  `build> "C:/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe" -j 12 test/wal_log_test.exe test/install_atomicity_test.exe test/wal_timeline_test.exe test/object_store_test.exe test/crash_matrix_smoke_test.exe` → `BUILD_RC=0`（最终一次 `ninja: no work to do.`）
- WSL/Linux（`build-linux/`，gcc，RelWithDebInfo）：
  `wsl -d Ubuntu -- bash -lc 'cd .../build-linux && ninja -j 14 test/wal_log_test test/install_atomicity_test test/wal_timeline_test test/object_store_test test/crash_matrix_smoke_test'` → `[5/5] Linking ...`，`BUILD_RC=0`

运行脚本（可复跑）：`artifacts/p0_1_p0_3/run_windows_targets.sh`、`run_linux_targets.sh`、`run_linux_rounds.sh`。

### 4.1 Windows（`build/test/*.exe`）3 轮（`artifacts/p0_1_p0_3/win_integrated_run{1,2,3}/`）

| target | run1 | run2 | run3 |
|---|---|---|---|
| wal_log_test | rc=0，20 passed/0 failed/0 skip | rc=0，20/0/0 | rc=0，20/0/0 |
| install_atomicity_test | rc=0，3 passed/0 failed/7 skip | rc=0，3/0/7 | rc=0，3/0/7 |
| wal_timeline_test | rc=0，23 passed/0 failed/0 skip | rc=0，23/0/0 | rc=0，23/0/0 |
| object_store_test | rc=0，30 passed/0 failed/1 skip | rc=0，30/0/1 | rc=0，30/0/1 |
| crash_matrix_smoke_test | rc=0，3 passed/0 failed/5 skip | rc=0，3/0/5 | rc=0，3/0/5 |

（skip 均为既有平台差异登记：Windows 无 POSIX fork/exec 真崩 harness、目录符号链接等；**0 failed**。）

聚焦复跑（`--gtest_repeat=3`，日志 `focused_*.log`）：
- `install_atomicity_test.InstallBaseFailureFencesNodeUntilRestart` → **3/3 OK**（P0-3 产品缺口验收）
- `wal_log_test` 的 6 个 Reset/Truncate/Rewind 用例（含 5 个新增）→ 18/18 OK（3 轮×6）
- 平台真实删段用例在 Windows 上每次耗时约 160ms（`filesystem_retry` 5 次退避），符合预期

### 4.2 Linux/WSL（`build-linux/test/*`）3 轮（`artifacts/p0_1_p0_3/linux_run{1,2,3}/`）

| target | run1 | run2 | run3 |
|---|---|---|---|
| wal_log_test | rc=0，20 passed/0 failed/0 skip | rc=0，20/0/0 | rc=0，20/0/0 |
| install_atomicity_test | rc=0，9 passed/0 failed/1 skip | rc=0，9/0/1 | rc=0，9/0/1 |
| wal_timeline_test | rc=0，24 passed/0 failed/0 skip | rc=0，24/0/0 | rc=0，24/0/0 |
| object_store_test | rc=0，35 passed/0 failed/0 skip | rc=0，35/0/0 | rc=0，35/0/0 |
| crash_matrix_smoke_test | rc=0，7 passed/0 failed/1 skip | rc=0，7/0/1 | rc=0，7/0/1 |

（Linux 比 Windows 多出的用例是 POSIX-only：符号链接/权限/真崩 harness；skip 1 = child-only crash workload。）

聚焦复跑：`InstallBaseFailureFencesNodeUntilRestart` 3/3 OK；P0-1 六个用例 18/18 OK
（`focused_install_fence_linux.log`、`focused_p0_1_linux.log`）。
POSIX 只读目录注入在 WSL（uid=1000，非 root）下**真实执行并通过**，不是 skip。

### 4.3 静态门禁

`bash scripts/linux/verify_phase6.sh --static-only` → `static gate PASS`（日志
`static_gate_after_rebaseline.log`）：

```text
[p6] PASS  S1 Phase 6 文件存在（20 个）
[p6] PASS  C1 disk 25 不变（25 个 WAL/Snapshot/HardState/SqlCommand/SQP5 文件 sha256）  [files=25]
[p6] PASS  A2 ReplicaServer 公有声明 = 65 条（兼容 API = 61）
[p6] PASS  A3 公有声明逐字等于 public_api_61.txt 基线
[p6] PASS  S4 S3 可选适配静态契约 / S5 CI 接线
[p6] static gate PASS
```

## 5. 验收对照（doc37）

### P0-1 验收

| 验收项 | 结果 | 证据 |
|---|---|---|
| Windows 该用例 3/3 通过（install_atomicity） | ✅ | `win_integrated_run{1,2,3}/install_atomicity_test.log` + `focused_install_fence_win.log`（3/3 OK） |
| 删除失败注入进入 FENCE，不产生 `wal hole` | ✅ | `WalLogTest.ResetRemoveFailureDuringRecoveryFencesInsteadOfWalHole`：`Build()` false、error 含 `wal_fence`/`cannot remove wal segment`、目录中无 `base+1` 新段；二次 `Open+Recover` 旧段链成功 5 条 |
| Linux 回归 | ✅ | `linux_run{1,2,3}` 全 rc=0；P0-1 用例 18/18 OK |
| `Reset` 返回 bool+error（原签名已是 bool，本次补"真的返回失败"） | ✅ | `Reset` 删除循环检查 + `RemoveSegmentFile` |
| 删除失败用 `filesystem_retry` 重试 | ✅ | `file::RemoveAllWithRetry`（Windows 5 次 10–40ms 退避 / POSIX 单次），日志可见 `[filesystem_retry] remove_all failed (attempt N/5)` |
| 仍失败 → FENCE/拒绝安装，不静默 | ✅ | `RaftNode::RecoverFromWal` → `wal_fence: cannot rebase wal to snapshot base: cannot remove wal segment...`；安装路径 → `install_fenced`（既有用例继续通过） |

### P0-3 验收

| 验收项 | 结果 | 证据 |
|---|---|---|
| Windows 5 例失败清零（4 测试侧 + install_atomicity） | ✅ | Windows 3 轮 5 target 全 rc=0、0 failed（§4.1） |
| 不允许通过放宽断言"变绿" | ✅ | POSIX 断言逐字保留；Windows 用 `#if defined(_WIN32)` 显式断言平台真实语义并写注释；未删任何用例、未 `GTEST_SKIP` 掉原失败用例 |

## 6. 改动文件清单

只改了 7 个文件（+ 本报告/证据文件）：

```text
src/include/replication/wal_log.h                 P0-1：测试探针 + RemoveSegmentFile 声明
src/replication/wal_log.cpp                       P0-1：删段失败检查/重试/FENCE 上游可见
test/recovery/wal_log_test.cpp                    P0-1：+5 个用例（含删除失败注入）
test/recovery/install_atomicity_test.cpp          P0-3/产品缺口验证：真实重启语义（作用域析构）
test/replica/wal_timeline_test.cpp                P0-3：PathForWalDir 平台分隔符
test/replica/object_store_test.cpp                P0-3：2 例 Windows 平台断言
test/support/faulty_fs.h                          P0-3：Windows _commit 可写句柄
```

未改：`wire`/`disk` 编解码与格式文件、`tcp_transport.h`（61 API）、CMakeLists（无新增文件，
GLOB 无需 reconfigure）、`tools/**`、`scripts/**`、`docs/**`（文档状态留给 lead/文档收口）。

> 同工作区其它 subagent（P0-2 归档 timeline）改的 `src/replication/wal_archive.*`、
> `wal_timeline.*`、`src/bustub_replica/*` 等不属于本报告改动；Windows/Linux 最终构建包含它们
> （集成分支上 5 target 仍全绿）。P0-2 未改 disk-25 文件，无需重基线。

## 7. 不变式证据（wire / disk / 61 API）

- **wire**：未改 `src/replication/tcp_transport.cpp`、`raft_messages.h`、`client_messages.h`、
  `version.h`。复核：`kMagic=0x314C5242`、帧 `kProtocolVersion=3`、
  `kReplicationVersion="0.4.0"`/快照 `kProtocolVersion=4` 均与基线一致
  （`artifacts/p0_1_p0_3/wire_invariant_check.log`）。
- **disk**：按 doc31 §6.2 先例对 `wal_log.h`/`wal_log.cpp` 做**可审计重基线**（仅错误处理代码，
  不写字节），旧/新哈希 + 逐行 diff 留档：`artifacts/ci/p0_1/frozen_header_diffs.md`、
  `artifacts/ci/p0_1/logs/`；`sha256sum -c` 25/25 OK；gate C1 PASS。
- **61 API**：`ReplicaServer` 公有声明 65 条 / 兼容 API 61 条逐字不变，gate A2/A3 PASS。

## 8. 证据索引

```text
%TEMP%\p0_wal_backup\                         改动前备份（SHA256SUMS 已校验）
artifacts/p0_1_p0_3/REPORT.md                 本报告
artifacts/p0_1_p0_3/win_integrated_run{1,2,3}/  Windows 3 轮 log/xml/summary
artifacts/p0_1_p0_3/linux_run{1,2,3}/          Linux 3 轮 log/xml/summary
artifacts/p0_1_p0_3/focused_*.log              聚焦复跑（install fence / P0-1 用例 ×3）
artifacts/p0_1_p0_3/static_gate_after_rebaseline.log
artifacts/p0_1_p0_3/wire_invariant_check.log
artifacts/p0_1_p0_3/run_windows_targets.sh / run_linux_targets.sh / run_linux_rounds.sh
artifacts/ci/p0_1/frozen_header_diffs.md       disk-25 重基线证据（旧/新哈希、diff、理由）
artifacts/ci/p0_1/before/                      改动前 wal_log.h/.cpp 副本
artifacts/ci/p0_1/disk_format.sha256.before_p0_1  重基线前 manifest
artifacts/ci/p0_1/logs/                        diff / disk check / manifest diff
```

## 9. 回滚点

1. `%TEMP%\p0_wal_backup\`：把 `src_replication/`、`src_include_replication/`、`test_recovery_full/`、
   `test_replica_full/`、`test_support/` 覆盖回工作区对应目录；`CMakeLists.*.txt` 未改无需回滚。
2. `artifacts/ci/p5_s1_baseline/disk_format.sha256`：用
   `artifacts/ci/p0_1/disk_format.sha256.before_p0_1` 覆盖回退（旧哈希 2 行 + 删 P0-1 注释块）。
3. 新增证据目录 `artifacts/p0_1_p0_3/`、`artifacts/ci/p0_1/` 可直接删除。
4. 回滚后需重新构建（`build/` 与 `build-linux/` 的 5 个 target 各重编/重链一次）。

## 10. 备注 / 残余

- `install_atomicity_test` 的 Windows 失败**根因是测试假场景**（同一进程里旧 rig 未析构就新建 rig，
  旧 WAL 句柄占用导致新实例删不掉旧段）；真实重启（进程退出）不会有该占用。P0-1 修复让"真删不掉"
  变成显式失败 + FENCE，而测试侧按真实重启修正了假场景，二者配合才达到 "Windows 3/3 通过"。
- `wal_log.cpp` 的 `SaveManifest` 仍有"先 remove 再 rename"的 Windows 专用处理（未被 P0-1 改动）；
  其失败已经返回 false（`manifest rename failed`），不在本次静默忽略范围内。
- Windows 真崩（POSIX fork/exec harness）与目录符号链接等用例仍按既有平台差异 skip（本次未改，
  不属于 P0-3 的 4 个测试侧修复目标）。
- `verify_phase5.sh` 的静态门禁因为后续 Phase 6/7/方向一演进已陈旧（24/45，与本次改动无关，
  也不在 `ci.sh` 中）；CI 使用的 `verify_phase6.sh --static-only` 本次 PASS。
