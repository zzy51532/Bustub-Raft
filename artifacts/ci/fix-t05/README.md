# T05：B6 生命周期加固 + C15 锁序契约落地（证据包）

> 任务：`docs/整合/17_Phase4后续执行计划.md` §3 T05（B6 + C15），按 lead 的收口版本执行：
> 只做 **B6 生命周期**（Start/StartRaft 幂等、Shutdown 顺序、停机快速失败、WalWriter
> Submit/Stop 竞态、main 启动失败早退）与 **C15 契约落地**；**不改** RaftNode/S4、
> 快照语义、`build/`、`snapshot_service`。
>
> 角色：`t05-lifecycle`；执行时间：2026-11-27 10:16–10:33（Asia/Shanghai）；
> 平台：WSL2 Ubuntu（g++ 15.2.0 / CMake 4.2.3 / Ninja 1.13.2 / 16 vCPU）；
> 构建目录：`/home/administrator/bustub/build-linux`（RelWithDebInfo）、`build-tsan`（TSan）。
> **结论：全部 PASS（构建 0 error；指定 5 target + 附加回归 24 target 全绿；TSan 0 警告）。**

---

## 1. 改动文件（仅 5 个，无其它写入）

| 文件 | 改动 |
|---|---|
| `src/include/replication/tcp_transport.h` | +C15 契约文件头段（约 90 行）；`Lifecycle` 状态枚举 + `lifecycle_latch_` / `shutdown_latch_` / `shutdown_done_` / `stopping_`；Start/Stop/StartRaft/StopRaft/Shutdown 契约注释；删除 `stop_latch_` |
| `src/replication/tcp_transport.cpp` | 生命周期状态机 + 幂等/互斥；`tls_server_thread` 线程归属检测；`Shutdown` 顺序与一次性收口；`stopping_` 置位 + `Propose/Query/ReplicateOnce/Apply` 入口快速失败 |
| `src/include/replication/wal_writer.h` | `stop_latch_`（Stop 串行化）；`Submit/Loop/Stop` 的竞态契约注释 |
| `src/replication/wal_writer.cpp` | `Submit` 在 `mutex_` 下完成"停止判定 + 入队 + 等待"；`Stop` 幂等/终态、排空 + 兜底唤醒；`Start` 拒绝 Stop 后重启 |
| `tools/bustub-replica/main.cpp` | 早退统一走 `shutdown_and_fail`（先 HTTP Stop、再 `server.Shutdown()`），修 R-TH-07 析构 UAF |

**未触碰**：`src/replication/raft_node.*`、`src/replication/snapshot_service.*`（SHA256 与开工时一致：
`794ae071…`）、`src/replication/snapshot_store.cpp`、`build/`、任何 wire/disk 格式。
> 注：`snapshot_store.cpp` / `snapshot_state_test.cpp` 在 10:20 由其它任务修改，不属于本任务。

基线与改动后 SHA256：`sha256_before.txt` / `sha256_after.txt`；可直接 review 的 diff：`diff_*.patch`
（`--strip-trailing-cr` 生成，便于阅读；`baseline/` 是逐字节回滚用的原始文件）。

回滚：把 `baseline/{tcp_transport.h,tcp_transport.cpp,wal_writer.h,wal_writer.cpp,bustub-replica-main.cpp}`
拷回对应路径即可（`wal_writer.*` 与 `main.cpp` 的基线经 SHA256 核对与开工前逐字节一致；
`tcp_transport.*` 取自 `%TEMP%\t05_backup\`）。

---

## 2. 实现要点

### 2.1 Start/StartRaft 幂等与互斥（B6；C15-6 第 1–3 条）

- `tcp_transport.h` 新增 `enum class Lifecycle { kStopped, kStarting, kRunning, kStopping, kTerminated }`
  与 `lifecycle_latch_`；`Start()` 只允许成功一次：
  - 运行中/重复 Start → 返回 `false` + `lifecycle_reject` 告警，不碰 socket、不会对 joinable
    `std::thread` 赋值（旧实现并发 Start/StartRaft 可 `std::terminate`）；
  - Start 失败（端口占用等）→ 回 `kStopped`，允许换配置重试；
  - `Stop()` 后不可再 Start（旧实现 `stop_` 不复位 → 二次 Start "假启动"，线程立刻退出）。
- `StartRaft()` 在 `lifecycle_latch_` 下做"已在跑 → no-op"；并发/重复 StartRaft 不再 terminate；
  `StartRaft/StopRaft` 仍可反复配对（测试依赖，例如 `raft_p0_regression_test` 先 `StopRaft` 冻住状态再断言）。
- `StopRaft()/Stop()/Shutdown()` 全部幂等；`Shutdown` 由 `shutdown_latch_` 串行化，`shutdown_done_`
  让析构里的第二次调用直接返回（不再碰可能已先析构的依赖对象）。
- 禁止在 server 自己的线程（accept/worker/raft）里调 Stop/StopRaft/Shutdown/StartRaft：
  `tls_server_thread`（thread_local 归属标记）检测 → 记录 `lifecycle_reject reason=from_own_thread`
  并拒绝，绝不 join 自己（C15-6 第 3 条 / doc15 LK15-12）。

### 2.2 Shutdown 顺序 + 停机快速失败（B6；C15-6 第 2/7 条）

- 顺序保持并写死：**StopRaft（不再选举/心跳）→ Stop（join accept/worker）→ WalWriter::Stop（排空+join IO）**；
  外部写线程（txn_monitor/snapshot 线程）与 HTTP 由装配层先停（两个 main 各自保持）。
- `Shutdown()/Stop()` 一进来先置 `stopping_`（atomic）：
  - `Propose`：入口快速失败（不再入 WAL、不再等 10s 提交 deadline）；等待循环条件也检查；
  - `Query`：入口快速失败（不再发 ReadIndex 心跳、不再等 2s）；
  - `ReplicateOnce`：入口直接返回（不再组包/发 RPC/推进 commit）；
  - `Apply`：入口返回 `success=false`（不再截断/追加日志/写 WAL；leader 视为丢包，恢复后重发）。
- 结果：`Stop()` join worker 的最坏等待回到 accept 轮询/单帧处理量级，不再被 10s/2s 业务超时放大。

### 2.3 WalWriter::Submit 与 Stop 竞态（父任务第 3 项）

旧实现：`Submit` 先入队、释放锁，再二次加锁等 `task->done`。若 `Stop()` 在两步之间把 IO 线程
join 掉，任务永远不会被消费/置 `done` → 调用方（Propose/Apply/TruncateStorage…）**永久阻塞**；
且并发 `Stop()` 会 double join（UB）。

修复：
- `Submit` 在**同一把** `mutex_` 下完成"`stop_`/`running_` 判定 → 入队 → 等待 done"；
  Stop 之后提交立即返回 `false`（错误 "wal writer is stopping"）。
- `Stop` 由 `stop_latch_` 串行化（并发第二个调用直接返回），先置 `stop_`（`mutex_` 下，与 Submit 互斥），
  notify 后 join IO 线程；join 完再兜底把残留任务标失败 + `completion_cv_` 唤醒，杜绝永久等待。
- `Stop` 是终态：`Start` 拒绝 Stop 后重启（与 ReplicaServer 生命周期语义一致），并置位未启动 writer 的 `stop_`。

### 2.4 main.cpp 启动失败早退（父任务第 4 项；R-TH-07）

`bustub-replica/main.cpp` 中 `server` 声明在 `state_machine/metrics/transport/wal_log/snapshot_store/
hard_state` **之前**，按逆序析构时依赖对象先于 server 销毁；启动失败直接 `return 1` 时，
raft/worker/WalWriter 线程可能仍在使用已析构对象 → 析构期 UAF（HTTP 绑定失败路径尤其明显）。

修复：`server` 之后的所有早退（open raft wal / recover / hard state load / load hard state /
bind / metrics Start 失败，共 6 处）统一走 `shutdown_and_fail`：`http_server->Stop()`（若有）→
`server.Shutdown()`（幂等，StopRaft→Stop→WalWriter::Stop）→ `return 1`。正常路径仍保持
"txn_monitor join → HTTP Stop → server.Shutdown()"。

### 2.5 C15 契约文件头（`tcp_transport.h:181-268`）

照 doc15 落地：C15-1 唯一 Raft 锁；C15-2 的 4 条有序边 + F1–F7 禁止反向边；C15-3 `latch_` 临界区
禁令 + 2 条历史例外（`PersistHardStateLocked` fsync、`log_append_latch_` 内等 WAL 组提交）；
C15-4 的 9 条"释放后重取"结构；C15-5 两把外层日志锁分工；C15-6 线程/生命周期契约；
C15-7/9 回调与指标边界；C15-8 setter 冻结（保留运行期兼容 + 告警，不做 assert-only，因为
`chunked_snapshot_test` 有 Start 后 `SetTransport` 的既有用法）；C15-10 时序常量表。
S4a/S4b 迁移时按"只改前缀、不合并临界区、不改常量"执行。

---

## 3. 验证证据（全部为最终源码上的复跑）

| 项 | 结果 | 证据 |
|---|---|---|
| 构建（RelWithDebInfo） | **0 error**：指定 5 target + tcp_robustness + bustub-replica + 24 个回归 target | `final_build.log` |
| 指定 target：`election_test` | 4/4 PASS | `final_election_test.log` |
| 指定 target：`multi_node_test` | 6/6 PASS | `final_multi_node_test.log` |
| 指定 target：`fault_injection_test` | 5/5 PASS | `final_fault_injection_test.log` |
| 指定 target：`startup_test` | 6/6 PASS | `final_startup_test.log` |
| 指定 target：`log_replication_test` | 9/9 PASS | `final_log_replication_test.log` |
| 附加 `tcp_robustness_test` | 3/3 PASS；`--gtest_repeat=10 --gtest_shuffle` PASS | `final_tcp_robustness_test.log`、`final_tcp_robustness_repeat10.log` |
| 宽广回归（ReplicaServer/WalWriter 相关 24 target） | **全绿**（含 protocol/metrics/durability/raft_p0/chunked/snapshot/partition/symmetric/faults/prevote/…/raft_node/sql_replica_service） | `broad_summary.txt` |
| TSan（build-tsan，6 target） | **0 warning**（含 lock-order-inversion/data race） | `tsan_summary.txt`、`tsan_warnings.txt`（空）、`final_tsan_*.log` |
| 定向探针 A：WalWriter Submit/Stop 竞态 | PASS：8 线程并发 Append 时 Stop 0ms 返回；Stop 后 Append 0ms 失败；4 线程并发 Stop 正常返回；Stop 后不可重启 | `probes.log`（源码：`probes/t05_probe_wal.cpp`） |
| 定向探针 B：生命周期 | PASS：二次 Start 返回 false 且仍对外服务；Stop 后 Start 拒绝；8 线程并发 StartRaft/StopRaft 无 terminate/无挂起；StartRaft 可重启；4 线程并发 Shutdown 串行返回；停机中 Propose 0ms 失败；带 WalWriter 的 Shutdown 20ms 完成；重复 Shutdown 安全 | `probes.log`（源码：`probes/t05_probe_lifecycle.cpp`） |

复跑命令（WSL）：

```bash
cd /home/administrator/bustub
cmake --build build-linux -j16 --target election_test multi_node_test fault_injection_test \
  startup_test log_replication_test tcp_robustness_test bustub-replica
for t in election_test multi_node_test fault_injection_test startup_test log_replication_test tcp_robustness_test; do
  ./build-linux/test/$t --gtest_brief=1
done
TSAN_OPTIONS="halt_on_error=0" ./build-tsan/test/election_test --gtest_brief=1   # 其余同理
```

---

## 4. 残留风险 / 不在本次范围

1. **`replicationd.cpp` 仍有同类早退窗口**（`server.Start()` 之后、HTTP 失败 `return 1`）：其依赖
   `unique_ptr` 声明在 `server` 之后，理论上仍可能在 server 之前析构。按 lead 收口范围本次只改
   `tools/bustub-replica/main.cpp`；建议 T08/后续任务用同样的 `shutdown_and_fail` 收口并调整声明顺序。
2. **`StopRaft` 的上界未改动**（R-TH-05/06，doc17 标 P2 留 Phase 5）：若 raft 线程正卡在一次
   RPC（socket 默认 3s 超时）里，`StopRaft` join 最坏仍是秒级；本次保证的是"停机中不再发新 RPC +
   Propose/Query/Apply 快速失败"，未把 RPC 可中断化（属于行为变化，不在 T05 收口范围）。
3. **setter 冻结仍是 warning-only**（C15-8）：为兼容 `chunked_snapshot_test` 的 Start 后
   `SetTransport` 用法，本次未做 assert-only；S4b 构造注入后由 S6 收紧。
4. `Stop()`/`Shutdown()` 后不能重启是刻意语义：同对象 `Start()` 返回 false（tests 用
   "杀节点→重建对象"模式，与 doc15 §5.5 第 4 条一致）。
