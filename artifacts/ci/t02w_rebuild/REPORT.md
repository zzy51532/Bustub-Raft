# T02w Windows 合并重建验证报告（RelWithDebInfo / Ninja / 39 recovery+replica 目标）

> 任务：`t02w-rebuild`（仅构建/测试，不改源码/CMake，不删 `build/`）
> 执行：子代理 `t02w-rebuild`，2026-11-27 10:57–11:06（Asia/Shanghai）
> 平台：Windows 10.0.26200 · MinGW g++ 13.2.0 · CMake 3.31.6-msvc6 · Ninja 1.12.1 · 16 vCPU
> 构建目录：`build/`（**复用**，未删除；RelWithDebInfo + Ninja）
> 源码快照：`T04 + T05 + T17 + T17F + t02w` 合并树（pre-T06），538 文件清单
> `src_hash_prebuild.txt`，清单 SHA256 `e739978e…`
> 证据根：`artifacts/ci/t02w_rebuild/`

---

## 0. 结论（先看 5 条）

1. **构建 0 error / 0 warning**：默认 `all` 目标 24/24 步、39 个 recovery/replica test 目标 64/64 步，均 exit 0；
   39 个测试 exe 全部在 10:58:42–10:59:00 重新链接（早于并行 T06 的首次写盘 10:59:45，快照纯净）。
2. **39/39 目标全部可执行、全部 rc=0**：3 轮全量重复（run1/run2/run3）结果完全一致 ——
   每轮 **181 executed / 177 passed / 0 failed / 4 skipped**；XML 交叉校验同样 181/0/4；
   0 超时、0 `FAILED`、无残留进程。
3. **Windows 侧既有红测全部转绿**：`chunked_snapshot_test`（T17/B9）4/5 红 → **8/8 绿**；
   `sql_state_machine_test`（t02w）16/17 → **17/17 绿**；`snapshot_state_test`（T17F flake）→ **10/10 ×3 轮绿**。
4. **与 Linux 的差异全部是既有 POSIX-only 编译/运行排除，无新增平台差异**：
   Linux 参考 214 用例 = Windows 执行 181 − 1 个 Windows-only stub + **34 个 Linux-only 用例**（POSIX 守卫编译掉）；
   Windows 侧 4 个 skip 均为登记在案的 POSIX-only 跳过（3 个真实用例 + 1 个 stub），无失败。
5. **快照时效声明**：并行任务 T06（消息头）在本轮构建完成后（10:59:45 起）修改了 6 个文件并新增 1 个文件；
   本报告结果对应 **pre-T06 合并树**（即任务清单要求的 T04/T05/T17/T17F/t02w）。
   T06 落地后需按同一流程再做一次增量 rebuild + 复跑（脚本可直接复用：`run_tests39.sh`）。

---

## 1. 源码快照（构建/测试实际使用的树）

- 清单：`find src test tools -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.c' -o -name 'CMakeLists.txt' \)`，
  **538 个文件**，逐文件 SHA256 → `src_hash_prebuild.txt`（清单 SHA256 `e739978e6a1452b8ad544c2e0ec1a53c8388da1032ff1411cb341d0f48af3c16`）。
- 根 `CMakeLists.txt` 未动：SHA256 `1e2e98878909077b08657945cac89c29b3e76ac64de8a662a1038fce923f3b99`，mtime `2026-04-02 06:46`。
- 该快照已含的任务修复（清单中对应 SHA256）：

| 文件 | mtime | 归属 | 快照 SHA256（前 16 位） |
|---|---|---|---|
| `test/recovery/chunked_snapshot_test.cpp` | 10:02 | T04 | `caebd90579482ee8…` |
| `test/recovery/fault_injection_test.cpp` | 09:59 | T04 | `281773241ebfe675…` |
| `src/include/replication/snapshot_service.h` | 09:57 | T04 | `b65652d26022df3a…` |
| `src/replication/snapshot_service.cpp` | 09:58 | T04 | `794ae071a4d4145d…` |
| `src/bustub_replica/sql_state_machine.cpp` | 10:11 | t02w | `352c7c167441d85b…` |
| `src/replication/snapshot_store.cpp` | 10:20 | T17/T17F | `8e1fbadc14ae6f02…` |
| `test/recovery/snapshot_state_test.cpp` | 10:20 | T17F | `5c7ad294bfe50c6f…` |
| `src/include/replication/tcp_transport.h` | 10:22 | T05 | `7589c2bcb0c702be…` |
| `src/include/replication/wal_writer.h` | 10:25 | T05 | `82b92aeeea674359…` |
| `src/replication/wal_writer.cpp` | 10:28 | T05 | `1d21a3722bef615d…` |
| `tools/bustub-replica/main.cpp` | 10:29 | T05 | `7814104e1b0c6af7…` |
| `src/replication/tcp_transport.cpp` | 10:30 | T05 | `980829554c4a6ff8…` |

---

## 2. 构建

### 2.1 命令（`build/` 复用，未重新 configure、未删除）

```bash
# (1) 全部默认目标（all：libbustub + 3 个工具 + 全部 bin 工具）
"/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe" --build build -j 8
# (2) 39 个 recovery/replica test 目标（EXCLUDE_FROM_ALL，故单独构建）
".../cmake.exe" --build build -j 8 --target $(cat artifacts/ci/t02w_rebuild/targets39.txt)
```

### 2.2 结果

| 项 | 结果 | 证据 |
|---|---|---|
| `all` 目标 | **24/24 步，exit 0，0 error / 0 warning，11.3 s** | `logs/build_all.log` |
| 39 个 test 目标 | **64/64 步，exit 0，0 error / 0 warning，35.5 s** | `logs/build_tests39.log` |
| 编译单元 | 本轮新增编译：`tcp_transport.cpp`、`wal_writer.cpp`、`snapshot_service.cpp`、`sql_replica_service.cpp`、`replicated_wal.cpp` + 工具 main；`libbustub.a` 10:57:41 | 同上 |
| 工具产物 | `build/bin/{bustub-replica,bustub-sql-client,raftctl,replicationd}.exe` 10:57:42–44 | `stat` 记录见 §2.3 |
| 39 个测试 exe | 全部 10:58:42–10:59:00 重新链接（SHA256 清单：`tests/run1/exe_sha256.txt`，三轮一致） | `ls -l build/test/*.exe` |
| 对象新鲜度校验 | 解析 `compile_commands.json` 354 条：**353 个 .obj 的 mtime ≥ 对应 .cpp**；唯一例外 `snapshot_service.cpp` 是构建后 11:00:06 被并行 T06 改动（快照外漂移，见 §7） | 本次 `python` 校验输出 |
| `build/` 状态 | `build.ninja` 仍为 09:50（未重配）；`.ninja_log` 推进到 10:59:09；未删除任何构建产物 | `stat` |

39 个目标 = `test/recovery/*.cpp` 32 个 + `test/replica/*.cpp` 7 个（`test/recovery/recovery_test.cpp.disabled` 不是构建目标，按原状保留）。
目标清单：`artifacts/ci/t02w_rebuild/targets39.txt`。

> 注：`build/` 中其余 43 个非 recovery/replica test 目标属于 `EXCLUDE_FROM_ALL`，不在本任务给定的 39 目标清单内，
> 本轮未重建（其对象仍是 09:50 的旧构建）；若要求“连 43 个一起全量重编”，应待 T06 落定后另跑一次 `--target build-tests`。

---

## 3. 测试方法

- **每进程独立 `%TEMP%` 前缀**（任务硬要求）：每个测试进程启动前把 `TEMP`/`TMP` 指向
  `C:/Users/Administrator/AppData/Local/Temp/t02w_rebuild/<run>/<target>/` 的**独立空目录**（`TMPDIR` 置空），
  39 个进程互不共享临时目录；每轮开跑前整棵前缀删除重建。
- 参数：`--gtest_brief=1 --gtest_output=xml:<...>/<target>.xml`；`timeout 240s`；`stdin=/dev/null`；cwd=仓库根。
- 三轮全量重复：run1 11:03:21–11:04:05，run2 11:04:05–11:04:47，run3 11:04:47–11:05:28（每轮约 42–44 s）。
- 计数来源：gtest stdout 汇总行 + XML `<testsuites tests/failures>` 与 `<testsuite skipped>` 双路校验（每轮 XML 39/39 生成）。
- 脚本：`artifacts/ci/t02w_rebuild/run_tests39.sh`（可直接复用于 T06 落定后的复跑）。

---

## 4. 测试结果

### 4.1 三轮总量（完全一致）

| 轮次 | 目标数 | executed | passed | failed | skipped | rc≠0 | XML |
|---|---|---|---|---|---|---|---|
| run1 | 39 | 181 | 177 | **0** | 4 | 0 | 181/0/4 |
| run2 | 39 | 181 | 177 | **0** | 4 | 0 | 181/0/4 |
| run3 | 39 | 181 | 177 | **0** | 4 | 0 | 181/0/4 |

- 39/39 目标 rc=0；0 条 `FAILED`；0 次 timeout（240 s 上限，最长单目标 `compaction_test` 9 s）；
  无残留子进程。
- 逐目标结果：`tests/run{1,2,3}/summary.tsv`（含 XML 计数）、`tests/run1/*.log`、`tests/run1/*.xml`。

### 4.2 与 T02 Windows 基线（09:50–10:12，pre-fix 二进制）对比 —— 修复全部生效

| 指标 | T02 基线（canonical run5） | 本次（pre-T06 合并树） | 变化 |
|---|---|---|---|
| executed | 177 | **181** | +4（T04 新增用例：chunked +3、fault_injection +1） |
| passed | 168 | **177** | +9 |
| failed | 5（chunked 4 + sql_state_machine 1） | **0** | −5（T17 + t02w 修复） |
| skipped | 4 | 4 | 不变（均为 POSIX-only） |
| `chunked_snapshot_test` | 1 pass / 4 red（B9） | **8/8 pass** | T17 修复生效 |
| `sql_state_machine_test` | 16 pass / 1 red（close-before-remove） | **17/17 pass** | t02w 修复生效 |
| `snapshot_state_test` | 5 轮共 4/50 次执行红（flake） | **10/10 × 3 轮全绿** | T17F 修复生效 |
| `fault_injection_test` | 4/4 | **5/5** | T04 新增 1 用例且绿 |

### 4.3 逐目标表（Windows vs Linux 参考）

`Win executed` 含 skip；`Linux-only` 为 POSIX 守卫编译掉、Windows 无对应二进制的用例数。

| target | Linux cases (ref) | Win executed | Win pass | Win fail | Win skip | Linux-only (POSIX excluded) |
|---|---|---|---|---|---|---|
| append_batch_test | 2 | 0 | 0 | 0 | 0 | 2 |
| auth_test | 1 | 0 | 0 | 0 | 0 | 1 |
| chunked_snapshot_test | 9 | 8 | 8 | 0 | 0 | 1 |
| cluster_faults_test | 1 | 0 | 0 | 0 | 0 | 1 |
| compaction_test | 4 | 4 | 4 | 0 | 0 | 0 |
| crash_matrix_test | 4 | 0 | 0 | 0 | 0 | 4 |
| dst_test | 8 | 8 | 8 | 0 | 0 | 0 |
| durability_test | 6 | 4 | 4 | 0 | 0 | 2 |
| election_test | 4 | 4 | 4 | 0 | 0 | 0 |
| fault_injection_test | 5 | 5 | 5 | 0 | 0 | 0 |
| fault_rpc_test | 1 | 0 | 0 | 0 | 0 | 1 |
| file_util_test | 3 | 3 | 3 | 0 | 0 | 0 |
| idempotency_test | 4 | 4 | 4 | 0 | 0 | 0 |
| linearizability_test | 7 | 7 | 7 | 0 | 0 | 0 |
| log_recovery_test | 1 | 1 | 1 | 0 | 0 | 0 |
| log_replication_test | 9 | 9 | 9 | 0 | 0 | 0 |
| log_store_test | 3 | 3 | 3 | 0 | 0 | 0 |
| log_test | 3 | 3 | 3 | 0 | 0 | 0 |
| metrics_test | 3 | 1 | 1 | 0 | 0 | 2 |
| multi_node_test | 6 | 0 | 0 | 0 | 0 | 6 |
| partition_test | 3 | 1 | 1 | 0 | 0 | 2 |
| prevote_test | 2 | 0 | 0 | 0 | 0 | 2 |
| replication_concurrency_test | 1 | 1 | 0 | 0 | 1 | 0 |
| replication_protocol_test | 10 | 1（stub） | 0 | 0 | 1 | 10 |
| snapshot_state_test | 10 | 10 | 10 | 0 | 0 | 0 |
| snapshot_test | 1 | 1 | 1 | 0 | 0 | 0 |
| startup_test | 6 | 6 | 6 | 0 | 0 | 0 |
| symmetric_raft_test | 1 | 1 | 0 | 0 | 1 | 0 |
| tcp_robustness_test | 3 | 3 | 3 | 0 | 0 | 0 |
| wal_file_test | 9 | 9 | 8 | 0 | 1 | 0 |
| wal_log_test | 15 | 15 | 15 | 0 | 0 | 0 |
| wal_record_test | 3 | 3 | 3 | 0 | 0 | 0 |
| raft_node_test | 23 | 23 | 23 | 0 | 0 | 0 |
| raft_p0_regression_test | 6 | 6 | 6 | 0 | 0 | 0 |
| raft_state_test | 9 | 9 | 9 | 0 | 0 | 0 |
| sql_command_test | 5 | 5 | 5 | 0 | 0 | 0 |
| sql_replica_service_test | 2 | 2 | 2 | 0 | 0 | 0 |
| sql_state_machine_test | 17 | 17 | 17 | 0 | 0 | 0 |
| transport_port_test | 4 | 4 | 4 | 0 | 0 | 0 |
| **合计 (39)** | **214** | **181** | **177** | **0** | **4** | **34** |

恒等式：Linux 214 = (Win executed 181 − Windows-only stub 1) + Linux-only 34 = 177 pass + 4 skip − 1 stub + 34。

---

## 5. POSIX-only 清单与跳过原因（任务要求登记）

### 5.1 整目标编译掉（0 个运行时用例，进程 rc=0）

| 目标 | 被编译掉用例数 | 守卫位置 | 源码注释给出的原因 |
|---|---|---|---|
| `auth_test` | 1 | `auth_test.cpp:26` `#if !defined(_WIN32)` | POSIX-only：与其它真实 socket 集群测试保持一致 |
| `append_batch_test` | 2 | `append_batch_test.cpp:38` | 依赖真实 socket + 2 节点选举（Windows 集群测试时序不稳） |
| `cluster_faults_test` | 1 | `cluster_faults_test.cpp:62` | 靠真实选举与 socket，Windows 时序不稳（与其它对称集群测试一致） |
| `crash_matrix_test` | 4 | `crash_matrix_test.cpp:29/53/105` | **需要 fork + waitpid**（Windows 不可用） |
| `fault_rpc_test` | 1 | `fault_rpc_test.cpp:27` | 依赖真实 socket + 2 节点选举时序 |
| `multi_node_test` | 6 | `multi_node_test.cpp:32` | 集群测试对 Windows 调度时序敏感（仓库其它集群测试同约定） |
| `prevote_test` | 2 | `prevote_test.cpp:38` | 假 peer 用 **raw socket** 实现，避免平台差异 |

### 5.2 混合目标中部分用例被编译掉（合计 7）

| 目标 | 被排除用例 | 守卫位置 | 原因 |
|---|---|---|---|
| `chunked_snapshot_test` | `ChunkedSnapshotClusterTest.LeaderSendsSnapshotToLaggingFollower` | `chunked_snapshot_test.cpp:428` | 真 socket 多节点集群用例 |
| `durability_test` | `AckSurvivesKillNine`、`VoteSurvivesKillNine` | `durability_test.cpp:259` | **fork + kill -9** 只在 POSIX 可用 |
| `metrics_test` | `HttpEndpointsAndCounters`、`RpcScopeCountsFailuresPerType` | `metrics_test.cpp:134/236` | 依赖 POSIX **raw socket / HTTP 客户端**（`arpa/inet.h`、`netinet/in.h`） |
| `partition_test` | `CrashedFollowerCatchesUpFromWal`、`RepeatedCrashesKeepCommittedPrefix` | `partition_test.cpp:68` | **kill -9 + 重启** 的崩溃恢复用例 |
| `replication_protocol_test` | 10 个真实 socket 协议用例（StatusFrameRoundTrip…BackpressureRejectsBeyondConnectionCap） | `replication_protocol_test.cpp:25`–`492` | POSIX raw socket 测试；Windows 只保留 `PosixOnly` stub |

### 5.3 运行时 `GTEST_SKIP`（Windows 上 4 个 skip，均有原因输出）

| 用例 | 位置 | 跳过原因（原样） |
|---|---|---|
| `ReplicationConcurrencyTest.StatusQueryNotBlockedBySlowFollower` | `replication_concurrency_test.cpp:73` | `POSIX-only test` |
| `ReplicationProtocolTest.PosixOnly`（Windows-only stub） | `replication_protocol_test.cpp:490` | `raw socket 测试只在 POSIX 上跑` |
| `SymmetricRaftTest.ThreeNodesElectReplicateAndFailover` | `symmetric_raft_test.cpp:75` | `对称 Raft 目前只在 Linux 上验证（Windows 走 ReplicatedWal 那条路径）` |
| `WalCrashTest.KillNineLeavesRecoverablePrefix` | `wal_file_test.cpp:176` | `fork/kill 只在 POSIX 上可用` |

---

## 6. 与 Linux 的差异

### 6.1 差异构成（无未登记差异）

- Linux 参考：**214 用例、0 失败**（来源见 6.2）。
- Windows：**181 executed**（177 pass + 4 skip + 0 fail）；另有 **34 个 Linux-only 用例**在 Windows 上被 POSIX 守卫编译掉。
- 即：**Windows 比 Linux 少执行 33 个用例** —— 34 个 Linux-only 用例被编译掉，另加 1 个 Windows 独有 stub 用例补位：
  `214 − 34 + 1 = 181`；**失败数同为 0**；没有任何 Windows 独有失败或 Linux 有而 Windows 无的“静默缺失”
  （34 个排除项均可定位到源码守卫）。
- 34 个 Linux-only 分布：整目标编译掉 17（7 个目标）+ `replication_protocol` 10 + `chunked_snapshot` 1 +
  `durability` 2 + `metrics` 2 + `partition` 2。

### 6.2 Linux 参考数据来源（非本次同刻复跑）

本机 WSL 的 `/home/administrator/bustub` 在本次验证期间正被并行 T06 子代理修改/构建（WSL 源树已含 T06 改动，
`build-linux/.ninja_log` 11:06 仍在更新），为避免互踩，本次**未**在 WSL 上复跑，Linux 侧引用既有证据：

| 来源 | 内容 |
|---|---|
| `artifacts/ci/20261127_baseline/summary.md` + `windows_summary.md` | T02 Linux 基线：39 文件全跑、38 target × 4 构建 0 失败、210 用例（pre-T04） |
| `artifacts/ci/fix-r-snap/README.md`（T04，WSL） | `chunked_snapshot 9/9`、`fault_injection 5/5` + 12 个相邻复制层 target 全绿（+3/+1 用例即 210→214 的来源） |
| `artifacts/ci/fix-t05/README.md`（T05，WSL） | 指定 5 target + 附加回归 24 target 全绿，含 `replication_protocol 10`、`metrics 3`、`durability 6` 等计数 |
| `artifacts/ci/t17f/README.md`（T17F） | WSL `snapshot_state_test 10/10`、并发 30/30；`chunked_snapshot_test` 集群用例在**未含 T04 修复的冻结树**上 A/B 失败率 8/30 vs 9/30（既有偶发） |

> 因此 Linux「214/214 预期绿」是由上述 post-fix 证据拼接（T04 增量 +3/+1 用例已逐项核对）；唯一已知 Linux 侧残余 flake
> 是 `chunked_snapshot_test` 的**集群用例**（T17F 记录的冻结树偶发），而该用例在 Windows 上正是被 POSIX 守卫编译掉的 1 个
> ——Windows 侧 8/8 绿与其不矛盾，也不构成 Windows 回归。如需“同一时刻 Windows/Linux 对应跑”的严格对照，应待 T06 落定后
> 由 Linux 侧单独复跑一次 39 target。

---

## 7. 源码漂移与适用范围（重要）

1. 构建/测试使用 **pre-T06 快照**：39 个测试 exe 链接时间 10:58:42–10:59:00，`libbustub.a` 10:57:41；
   并行 T06 子代理的**首次写盘为 10:59:45**（`src/include/replication/client_messages.h`）。
2. 构建后复算 539 文件 SHA256（`src_hash_postbuild.txt`，manifest `a3ec6128…`），相对 prebuild 的漂移
   全部来自 T06（`src_hash_drift_after_build.txt`）：新增 `client_messages.h`，修改 `tcp_transport.h`、
   `client_transport.h`、`in_memory_raft_transport.h`、`snapshot_service.cpp`、`sql_replica_service.h`
   （mtime 10:59:45–11:03:12）。**本任务未写任何 `src/test/CMakeLists`**。
3. 三轮测试期间上述 39 个 exe 的 SHA256 完全一致（`tests/run{1,2,3}/exe_sha256.txt`），未被并行构建覆盖；
   测试结果对 pre-T06 快照有效。
4. T06 落定后复跑步骤：`cmake --build build -j8` → `--target $(cat targets39.txt)` →
   `bash run_tests39.sh run_post_t06`（脚本自动每进程独立 `%TEMP%`，输出 `tests/run_post_t06/`）。

---

## 8. 证据索引

| 文件/目录 | 内容 |
|---|---|
| `logs/env.txt` | 工具链版本、CMakeCache 关键项、时间戳 |
| `logs/build_all.log` / `logs/build_tests39.log` | 两次构建完整输出（步数/警告/exit code/耗时） |
| `targets39.txt` | 39 个目标清单（构建与运行共用） |
| `src_hash_prebuild.txt` / `src_hash_postbuild.txt` / `src_hash_drift_after_build.txt` | 源码快照 SHA256 清单及构建后漂移 |
| `run_tests39.sh` | 复跑脚本（每进程独立 TEMP 前缀，gtest brief + XML） |
| `tests/run{1,2,3}/summary.tsv` | 逐目标 rc/耗时/ran/pass/fail/skip + XML 计数 |
| `tests/run{1,2,3}/{*.log,*.xml}` | 39×3 份 stdout 与 gtest XML |
| `tests/run1/skips_detail.txt` | 4 个 skip 的用例名 + 原因（含源码行号） |
| `tests/run1/failures_detail.txt` | 空（0 失败） |
| `table_per_target.md` | 逐目标对比表（同 §4.3） |
| `summary.json` | 机器可读汇总 |
