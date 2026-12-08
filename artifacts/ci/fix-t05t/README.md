# S4-B0-1（T05T）：T05 验收补齐 + A-23 数据竞争修复 + C3 setter 告警

> 任务来源：`docs/整合/19_S4入口终审.md` §11.1（S4-B0-1 T05T），doc13 §5.2 T-11/T-12/T-14、
> doc15 §8.5 T-LK-01/T-LK-06，doc19 §4.3 A-23/A-24/A-25。
> 角色：`s4b01-t05tests`；执行时间：2026-11-27 15:17–15:40（Asia/Shanghai）。
> 平台：Windows 工作区（编辑、备份）+ WSL2 Ubuntu（g++ 15.2.0 / CMake 4.2.3 / Ninja 1.13.2 / 16 vCPU），
> 构建目录 `/home/administrator/bustub/build-linux`（RelWithDebInfo）与 `build-tsan`（-fsanitize=thread -g -O1）。
> **结论：PASS** —— 指定 5 个 Linux target 全部 0 失败；新回归测试 7 用例全绿（repeat5 / shuffle3 稳定）；
> TSan 4 target 0 警告（新测试另 repeat3 仍 0）；既有波及测试 6 target 全绿。

---

## 1. 改动文件（3 个；不改 Raft 语义、不改 wire/disk 格式、不碰 `build/`）

| 文件 | 改动 |
|---|---|
| `src/include/replication/tcp_transport.h` | **A-23**：`bool shutdown_done_` → `std::atomic<bool> shutdown_done_`（+契约注释）；**C3/A-25**：新增私有 `WarnSetterAfterStart(const char *)` 声明 |
| `src/replication/tcp_transport.cpp` | **A-23**：`StartRaft`/`Shutdown` 的读、写改 `.load()/.store()`；**C3/A-25**：实现 `WarnSetterAfterStart`，在 9 个配置 setter（`SetWalStorage/SetSnapshotStore/SetStateMachine/SetClusterPorts/SetTransport/SetAuthToken/SetLeaseReadEnabled/SetLeaseDurationMs/SetMaxClockDriftMs`）入口先"短暂取 `lifecycle_latch_` 判 kRunning → 打一条 warn → 放锁再进 setter 自己的 `latch_`"；**不改 setter 返回值/语义**（C15-8 只告警，S4b 才收紧） |
| `test/replica/s4_lifecycle_regression_test.cpp` | **新增**（624 行，POSIX 用例 + Windows 编译安全 guard）：T-LK-01、T-14、T-11、T-12、T-LK-06×2、C3 共 7 用例 |

**未触碰**：`raft_node.*`、`snapshot_service.*`、`wal_writer.*`、任何既有测试文件、任何 CMakeLists、
任何 wire/disk 格式、Windows `build/`。变更面 = Windows 工作区 `find src test -newermt` 只列出上述 3 个文件。

### 1.1 A-23 修复说明（静态缺陷，TSan 路径已覆盖）

- 缺陷：`StartRaft()` 在 `lifecycle_latch_` 内读 `shutdown_done_`（`tcp_transport.cpp:1883`），
  `Shutdown()` 在 `shutdown_latch_` 内写（`:1930`）→ 两把不同锁保护同一普通 bool = 数据竞争（UB）。
  当前实际路径被 `stopping_`（atomic）先置位挡住，所以未观察到故障，但竞争客观存在（doc19 §4.3）。
- 修复：改 `std::atomic<bool>`（默认 `memory_order_seq_cst`，与既有 `stopping_` 风格一致），
  读写点只改为 `.load()/.store()`，语义不变（一旦 true，`StartRaft` 仍一律拒绝）。
- TSan：`s4_lifecycle_regression_test` 的 T-LK-06 用例并发 `Shutdown()` × `StartRaft()/StopRaft()`
  在 TSan 下 0 警告（见 §4）；旧代码的竞争窗口（不同锁的读写对）不再存在。

### 1.2 C3 setter warning（A-25）说明

- 行为：`lifecycle_ == kRunning` 时打 `event=setter_after_start op=<Setter> reason=config_frozen_after_start`
  一条 `kWarn`；否则静默。**不 assert、不返回失败、不丢配置**（`chunked_snapshot_test`/`cluster_faults_test`
  既有"Start 后 SetTransport"用法保持可用，见 §3 附加回归）。
- 锁序：helper 只短暂持 `lifecycle_latch_` 读状态，释放后才进入 setter 的 `latch_`；
  不引入 `latch_ → lifecycle_latch_` 方向（`Stop()` 持 `lifecycle_latch_` 等 worker 释放 `latch_`，
  反向嵌套会形成锁序反转）。实现注释里写明了这一点。
- 覆盖：`C3SetterAfterStartWarnsWithoutChangingBehavior` 断言 Start 前 0 告警、Start 后 4 次 setter =
  4 条告警、server 仍可服务且二次 Start 仍返回 false。

---

## 2. 新回归测试（test/replica/s4_lifecycle_regression_test.cpp，7 用例）

| 用例 | 对账 | 断言 |
|---|---|---|
| `Tlk01SetMetricsWhileHttpScrapeNoDeadlock` | T-LK-01（doc15 §8.5） | 按 `main.cpp` 生产顺序：`HttpServer` 先 Start，100 次 `GET /metrics` 与 `SetMetrics` 并发；30s watchdog 判挂起；100/100 scrape 200；`SetMetrics` <5s；Render 含 `raft_term/tcp_connections` |
| `Tlk14RepeatedSetMetricsWhileRenderNoDeadlock` | T-14（doc13 §5.2） | 一个线程 200× `registry.Render()`，主线程 10× `server.SetMetrics()`；20s watchdog；两线程 <5s 返回 |
| `T11ShutdownWithInflightProposeUnder2s` | T-11 | 3 节点真实 socket 集群；对 leader→两 follower 注入 `NetworkFaults{partition=true}` 使 commit 不前进；Propose 已 append 进等待循环后主线程 `Shutdown()`；断言 `Shutdown ≤ 2s`、Propose <9s 返回且 `success=false`；Shutdown 后 RPC <2s 失败 |
| `T12LifecycleIdempotentAndRestartRejected` | T-12 | 二次 `Start()` 返回 false；单节点提交正常；`StopRaft→StartRaft` 重入；`Shutdown` 两次（第二次 <1s no-op）；`Stop()` 后再 Start 返回 false；Shutdown 后 RPC <2s 失败 |
| `Tlk06ConcurrentStopAndStartRaftNoTerminate` | T-LK-06① | 一线程 `Stop()`、另一线程 20× `StartRaft()/StopRaft()` 并发；不 terminate/不挂起；收尾 `StartRaft→Shutdown→Shutdown` 幂等 |
| `Tlk06ShutdownFromWorkerThreadRejected` | T-LK-06② | `SetSqlHandler` 在 worker 线程内调 `Shutdown()`：被 `tls_server_thread` 归属检测拒绝（日志 `lifecycle_reject op=shutdown reason=from_own_thread`），SQL 请求仍正常应答 <2s，主线程仍可正常 Shutdown（旧代码会 join 自己 → 挂起） |
| `C3SetterAfterStartWarnsWithoutChangingBehavior` | C3/A-25 | Start 前 setter 0 告警；Start 后 4 个 setter 各 1 条 `setter_after_start`；server 仍可 QueryStatus、二次 Start 仍 false |

> T-LK-06 子用例③（运行期 setter × 并发 RPC 的 TSan 级配置冻结）按 doc15 §8.5 仍归 S4b/T08
> （当前预期红），文件头注释明确"不启用、不作门禁"；本任务只按 doc19 §11.1 补①②+C3 告警。

---

## 3. 构建与运行（WSL `build-linux`）

构建：`cmake -S . -B build-linux` 重新 configure（新测试文件由 `test/*/*test.cpp` glob 自动生成 target），
`ninja -C build-linux election_test multi_node_test fault_injection_test startup_test s4_lifecycle_regression_test` → **rc=0**。
日志：`linux/build.log`；运行日志 `linux/<target>.log`，汇总 `linux/summary.txt`：

| target | 结果 | 用时 |
|---|---|---|
| election_test | **[ PASSED ] 4 tests** | 2s |
| multi_node_test | **[ PASSED ] 6 tests** | 2s |
| fault_injection_test | **[ PASSED ] 5 tests** | 0s |
| startup_test | **[ PASSED ] 6 tests** | 0s |
| s4_lifecycle_regression_test（新） | **[ PASSED ] 7 tests** | 2s |

稳定性：新测试 `--gtest_repeat=5` 与 `--gtest_shuffle --gtest_repeat=3` 均全绿
（`linux/s4_lifecycle_regression_test_repeat5.log`、`linux/s4_lifecycle_regression_test_shuffle3.log`）。

附加回归（tcp_transport 改动波及：含 Start 后 setter 的既有用法）：`linux/extra/`，脚本 `run_linux_extra.sh`：

| target | 结果 |
|---|---|
| metrics_test | [ PASSED ] 3 tests |
| tcp_robustness_test | [ PASSED ] 3 tests |
| replication_protocol_test | [ PASSED ] 10 tests |
| chunked_snapshot_test | [ PASSED ] 9 tests |
| cluster_faults_test | [ PASSED ] 1 test |
| raft_p0_regression_test | [ PASSED ] 6 tests |

---

## 4. TSan（`build-tsan`，`-fsanitize=thread -g -O1`，`TSAN_OPTIONS=halt_on_error=0`）

脚本 `run_tsan_checks.sh`；日志 `tsan/`。

| target | 结果 | ThreadSanitizer WARNING |
|---|---|---|
| s4_lifecycle_regression_test | [ PASSED ] 7 tests | **0** |
| metrics_test | [ PASSED ] 3 tests | **0** |
| tcp_robustness_test | [ PASSED ] 3 tests | **0** |
| replication_protocol_test | [ PASSED ] 10 tests | **0** |

`tsan/tsan_warnings_total.txt` = **0**；新测试另 `--gtest_repeat=3` 仍 0 警告
（`tsan/s4_lifecycle_regression_test_repeat3.log`，A-23 的并发 Shutdown/StartRaft 路径被实际执行）。

---

## 5. 备份 / 回滚

- **改前原件（逐字节）**：`baseline/tcp_transport.h.orig`、`baseline/tcp_transport.cpp.orig`
  （SHA256 见 `sha256_before.txt`；与 Windows 工作区改动前文件一致），另在 `%TEMP%\t05t_backup\` 留了一份。
- **改后 SHA256**：`sha256_after.txt`（WSL 侧同一份文件已用 sha256 复核一致）。
- **可 review 的 diff**：`diff_tcp_transport.h.patch`、`diff_tcp_transport.cpp.patch`
  （`diff -u --strip-trailing-cr`，因 Windows 侧源文件是 CRLF）。
- **回滚**：新增测试可整体删除；源码两项各自独立，把 `baseline/*.orig` 拷回对应路径即可恢复到
  pre-T05T 的 T05 收口版（A-23 竞争/C3 告警回到未修状态），不影响其它文件。
- 与 S4-B0-2 基线的关系：lead 已确认 `R3_after` 按 **pre-T05T** 树抓取，本任务增量（2 改 + 1 新增，
  SHA256 见下）由 `s4b02-baseline` 在 MANIFEST / `R4a_before` 中登记。

### 5.1 SHA256

```text
# 改前（baseline）
1c5fc1c3312e0a6eded733c633410c8f4e981c5a229b38c35dc90d2f6d625ec9  tcp_transport.h
980829554c4a6ff8acdb70ffdd40a9608a13fbca899c2e00233e27d7849cef2b  tcp_transport.cpp
# 改后
998675bbbd714c4d14c3c9a8e5f8b4e381ce2611ab5f3647bf86602e9e682616  src/include/replication/tcp_transport.h
39c21d7c4ada5ffbd4d7816e5362935829a8cf8dd0a57af8e5bfcf12302bee66  src/replication/tcp_transport.cpp
1b57b815308e01dc68d8255e10509b04e2e5f0e120245de1a1042be462fc1f5b  test/replica/s4_lifecycle_regression_test.cpp
```

---

## 6. 未做/说明

1. **"先红后绿"**：本次未在 `%TEMP%` 重建 pre-T05 红树（doc19 §11.1 为"可"选项；旧代码的二次 Start
   是 `std::terminate`，T-12 无法安全构造红测，doc19 §4.3 A-27 已豁免）。T-11 的旧实现会因
   `Propose/Stop` join 关系在 `Shutdown()` 处阻塞到 10s deadline（静态推导），新测试的 `≤2s` 门禁即为其行为护栏。
2. **T-LK-06③（运行期 setter × 并发 RPC）** 未启用（预期红，归 S4b/T08）。
3. **未跑全量 `scripts/linux/ci.sh --quick`**（lead 本次指定 5 target；其余 38 target 的 quick CI 属 G2 收口动作）。
   已额外跑波及面最大的 6 个既有 target（§3），全绿。
4. 未触碰 Windows `build/`（本次所有构建都在 WSL `build-linux` / `build-tsan`）。
