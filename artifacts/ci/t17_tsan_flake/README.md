# T17-flake-fix：`raft_p0_regression_test` TSan/ASan flake 修复证据包

> 任务：按 `artifacts/ci/t16_s6/TSAN_FLAKE_ANALYSIS.md` §5 的建议，只改**测试 / 测试替身**：
> ① `InMemoryRaftTransport` 的 4 个调用计数改 `std::atomic<int>`；
> ② `raft_p0_regression_test.cpp` 中 `WaitUntil(role==LEADER)` 之后立即读计数的断言改为 `WaitUntil` 等计数；
> 并检查同类计数。构建 `build-linux` / `build-tsan` 的 `raft_p0_regression_test`、`replication_concurrency_test`
> 并跑 `--gtest_repeat=20 --gtest_shuffle`，确认 TSan 0 race。**未改生产代码，未触碰 `build/`**。
>
> 执行：子代理 `t17-flake-fix`，2026-11-27 20:14–20:30（Asia/Shanghai）。
> 结论：**修复完成，验证通过**。修复前基线 12 次 TSan 复现 6 次 warning / 5 次断言失败；
> 修复后 build-tsan 两批共 **80 次迭代（2 测试 × 20 × 2 批）0 warning / 0 失败**，
> build-linux 40 次迭代全绿，ASan 额外 20 次迭代全绿。

---

## 1. 改动范围（只改 2 个文件；均为测试替身 / 测试）

| 文件 | 性质 | before SHA256 | after SHA256 |
|---|---|---|---|
| `src/include/replication/in_memory_raft_transport.h` | 测试替身（文件头即标注 `In-memory RaftTransport (test double)`） | `fd26a8da5d480a68f607caa847905692582f8f56b52a4985c4b3eb097cd6e419` | `7b9fc289501e31f0ca57e9335c3751a2ef10496eb7acd958f011193c12d8e9ed` |
| `test/replica/raft_p0_regression_test.cpp` | 测试 | `f9d41bef80d2f4e44774e7ac1db25ef133bb539c919c8b33a99a9c548e5915b6` | `5294e3e9673bc0fe5529233dd942b1bb0bbac85cf5ff010bfb282f92c5b2c7da` |

改动 diff 见 `final.diff`（共 44 行）。核心内容：

```cpp
// in_memory_raft_transport.h
+#include <atomic>
 ...
-  int append_calls{0};
-  int vote_calls{0};
-  int snapshot_calls{0};
-  int legacy_snapshot_calls{0};
+  // 调用计数由 raft 后台线程自增、测试主线程读取，必须原子
+  std::atomic<int> append_calls{0};
+  std::atomic<int> vote_calls{0};
+  std::atomic<int> snapshot_calls{0};
+  std::atomic<int> legacy_snapshot_calls{0};
```

```cpp
// test/replica/raft_p0_regression_test.cpp:191-197
-  EXPECT_GE(peers.Transport()->vote_calls, 4);
-  EXPECT_GT(peers.Transport()->append_calls, 0);
+  ASSERT_TRUE(WaitUntil([&peers] { return peers.Transport()->vote_calls.load() >= 4; }, 1000)) ...;
+  ASSERT_TRUE(WaitUntil([&peers] { return peers.Transport()->append_calls.load() > 0; }, 1000)) ...;
```

生产代码 `src/replication/raft_node.cpp`、`tcp_transport.*` 等 0 改动（`find src test tools -newermt '2026-11-27 19:56'`
只列出上述 2 个文件）。

### 1.1 为什么这样修（与方法论文档一致）

1. **data race**：`append_calls++` 在 Raft 后台线程的 `ReplicateOnce()` 里执行（`raft_node.cpp:1083`），
   测试主线程在 `raft_p0_regression_test.cpp:197` 直接读；普通 `int` 无同步 → TSan data race
   （修复前基线日志 `logs/pre_1.log` 的栈：`InMemoryRaftTransport::SendAppendEntries` write vs
   `CmpHelperGT` main-thread read）。改 `std::atomic<int>` 后写/读都是原子操作，竞争消除。
2. **断言窗口**：`StartElection()` 先 `SetRole(LEADER)`（`raft_node.cpp:989`），其后的 `ReplicateOnce()`
   （`raft_node.cpp:1029`）才做 `append_calls++`。`WaitUntil(role==LEADER)` 返回后立刻读计数存在
   “角色已可见、首轮 AppendEntries 尚未发出”的合法窗口，sanitizer 放大该窗口 → 偶发 `actual: 0`。
   改为 `WaitUntil(append_calls > 0, 1000)` 后不再依赖窗口；`vote_calls` 同理改为等待式断言
   （两阶段选举固定 ≥4 次，正常立即满足，不引入额外延时）。

### 1.2 同类计数检查（结论：无需其他改动）

| 位置 | 使用方式 | 结论 |
|---|---|---|
| `test/replica/transport_port_test.cpp:63/75/78`（`transport.append_calls`、`inner.append_calls`） | 同一线程内同步调用后立刻断言 | 无并发，无竞态；`std::atomic<int>` 可隐式转 `int`，gtest 比较/打印正常。**已实测两构建 4/4 PASS**（见 §4.4），未改文件 |
| `test/recovery/chunked_snapshot_test.cpp:312-354`（`adopt_calls`/`install_base_calls`） | 直接同步调用 `SnapshotService::InstallChunk`，无后台线程 | 无竞态，未改 |
| `src/include/replication/fault_injection.h`（`append_calls_` 等） | 测试专用故障注入装饰器，仅 `fault_injection_test` / `crash_matrix_test` 使用 | 既有 TSan 全量 CI 中这两个 target 0 warning；本次两个目标测试不使用它，未改（不在本任务“raft_p0 测试替身”范围） |

另外 `AlwaysOnlinePeers` / `PartitionablePeers` 的 handler 在 `StartRaft()` 之前赋值，`PartitionablePeers::online_`
本来就是 `std::atomic<bool>`；除 4 个计数外没有其它“后台线程写、主线程读”的普通字段。

---

## 2. 修复前基线（证明验证方法能抓到该 flake）

用**改动前源码构建、改动前 TSan 二进制**（已归档 `before/raft_p0_regression_test.tsan.prefix.bin`，
SHA256 `5d690a3f39af1fc4a4774e55eec8323b25004adaf03e67c91372da4eb2134bda`）逐次跑 12 次：

```
SUMMARY: runs=12 tsan_warning=6/12 gtest_failed=5/12      （logs/pre_summary.txt）
```

- 6 次命中 `WARNING: ThreadSanitizer: data race`，栈均为
  `in_memory_raft_transport.h:30`（write, thread T1）vs `raft_p0_regression_test.cpp:197`（read, main thread）；
- 5 次同时有 gtest 失败（`Expected: (peers.Transport()->append_calls) > (0), actual: N vs 0`）；
- 1 次只有 race 无断言失败（race 的写恰好被 TSan 插桩后测试读到非 0）——与 `TSAN_FLAKE_ANALYSIS.md`
  记录的 4/20、1/10 同量级/更强（本次高命中为 TSan 插桩 + 基线二进制的正常波动）。

环境：WSL2 Ubuntu / g++ 15.2.0 / 16 核（`env.txt`）；基线跑时 loadavg 0.0–0.07（低负载）。

## 3. 构建结果（0 warning / 0 error）

| 构建目录 | 命令 | 结果 | 日志 |
|---|---|---|---|
| `build-linux`（RelWithDebInfo） | `cmake --build build-linux -j16 --target raft_p0_regression_test replication_concurrency_test transport_port_test` | rc=0，9 步全部成功，`warning:`/`error:` 计数 **0** | `logs/build_build-linux.log` |
| `build-tsan`（`-fsanitize=thread -g -O1`） | 同上 | rc=0，4 步全部成功（2 个测试对象重编 + 2 个链接；`replication_concurrency_test` 未受头文件改动影响，无需重编），`warning:`/`error:` 计数 **0** | `logs/build_build-tsan.log` |
| `build-asan`（额外验证，`-fsanitize=address`） | `--target raft_p0_regression_test transport_port_test` | rc=0 | `logs/build_build-asan.log` |

`build/`（Windows 构建）本次**未触碰**：本任务所有构建/运行命令只指向 `build-linux`、`build-tsan`、`build-asan`；
`build/` 下 20:14 后的文件变化来自并行的 `t18-windows-post-s6`（Windows post-S6 重建），与本任务无关。

## 4. 修复后验证

### 4.1 build-tsan × `--gtest_repeat=20 --gtest_shuffle`（任务要求项）

TSan 运行口径与 `scripts/linux/ci.sh` 一致：`TSAN_OPTIONS="halt_on_error=0"`，日志 grep `WARNING: ThreadSanitizer`。

| 批次 | 测试 | 迭代 | TSan warning | gtest 失败 | PASSED 行 | 结果 |
|---|---|---|---|---|---|---|
| 1（`after_tsan_*`） | raft_p0_regression_test | 20 | **0** | 0 | 20 | PASS |
| 1 | replication_concurrency_test | 20 | **0** | 0 | 20 | PASS |
| 2（`after_tsan2_*`） | raft_p0_regression_test | 20 | **0** | 0 | 20 | PASS |
| 2 | replication_concurrency_test | 20 | **0** | 0 | 20 | PASS |

批次 2（修正统计脚本的迭代计数正则后）的汇总输出：

```
raft_p0_regression_test: rc=0 iterations=20 tsan_warnings=0 gtest_failed_lines=0 passed_lines=20
replication_concurrency_test: rc=0 iterations=20 tsan_warnings=0 gtest_failed_lines=0 passed_lines=20
OVERALL rc=0
```

> 说明：批次 1 的统计脚本对“1 test from 1 test suite ran.”（单数 test）漏计迭代数，导致汇总打印
> `iterations=0`；原始日志 `after_tsan_replication_concurrency_test_repeat20.log` 里是 20 条 `ran.` + 20 条
> `PASSED` + 0 warning，批次 2 已修正脚本并复跑确认。两批合共 **build-tsan 80 次迭代（40 次 raft_p0 + 40 次
> replication_concurrency）0 data race**。

### 4.2 build-linux × `--gtest_repeat=20 --gtest_shuffle`（任务要求项）

| 测试 | 迭代 | 失败 | 结果 |
|---|---|---|---|
| raft_p0_regression_test | 20 | 0 | PASS |
| replication_concurrency_test | 20 | 0 | PASS |

汇总输出：`OVERALL rc=0`（`base_linux_*`）。

### 4.3 ASan 额外验证（对照分析文档 §1：run2 的 ASan 失败在同一断言行）

`build-asan` 重建后 `raft_p0_regression_test --gtest_repeat=20 --gtest_shuffle`：
`rc=0 iterations=20 gtest_failed_lines=0 asan_errors=0`（`logs/after_asan_raft_p0_regression_test_repeat20.log`）。
即“ASan 阶段同一断言的时序失败”也一并消失，佐证修复的是时序窗口而非掩盖竞争。

### 4.4 同头文件受影响的另一个测试

`transport_port_test`（`build-linux` 与 `build-tsan` 均为 4/4 PASS）——验证计数改 `std::atomic<int>` 后，
`EXPECT_EQ(transport.append_calls, 1)` 一类既有断言仍正常工作。

### 4.5 全量证据汇总

`logs/VERIFY_STATS.txt`（由 `verify_evidence.sh` 生成）给出全部 19 个日志的 iters / TSan warning / failed / passed 统计；
并确认 after-fix 日志中 **无** `in_memory_raft_transport.h` 旧 race 位置引用、**无** “data race” 字样。

## 5. 产物与复现

```
artifacts/ci/t17_tsan_flake/
├── README.md                 # 本文件
├── before/                   # 改动前 2 文件备份 + 改动前 TSan 二进制
├── before.sha256 / after.sha256
├── final.diff                # 本次修复 unified diff
├── env.txt                   # 验证环境（WSL2 / g++ / cmake / ninja / loadavg）
├── baseline_pre_fix.sh       # 复现修复前 flake（用改动前二进制 × N）
├── build_targets.sh          # 构建指定 build 目录的目标
├── run_repeat.sh             # 跑 repeat20+shuffle 并统计
├── run_asan_extra.sh         # ASan 额外验证
├── verify_evidence.sh        # 汇总统计
└── logs/
    ├── build_build-{linux,tsan,asan}.log
    ├── pre_1..12.log + pre_summary.txt
    ├── after_tsan_* / after_tsan2_* / base_linux_* / after_asan_*
    └── VERIFY_STATS.txt
```

复现命令（WSL，仓库根目录）：

```bash
bash artifacts/ci/t17_tsan_flake/build_targets.sh build-linux
bash artifacts/ci/t17_tsan_flake/build_targets.sh build-tsan
bash artifacts/ci/t17_tsan_flake/run_repeat.sh build-linux base_linux 20
bash artifacts/ci/t17_tsan_flake/run_repeat.sh build-tsan after_tsan 20
bash artifacts/ci/t17_tsan_flake/verify_evidence.sh
```

## 6. 回退方法（如需）

```bash
cp artifacts/ci/t17_tsan_flake/before/in_memory_raft_transport.h src/include/replication/in_memory_raft_transport.h
cp artifacts/ci/t17_tsan_flake/before/raft_p0_regression_test.cpp test/replica/raft_p0_regression_test.cpp
# 然后重建 build-linux / build-tsan 对应 target
```

## 7. 边界声明

- 只改 2 个文件（1 个测试替身头、1 个测试），未改 `src/replication/*.cpp`、wire/disk 格式、CMake、脚本。
- 未触碰 `build/`（Windows）；`build-linux` / `build-tsan` / `build-asan` 仅做增量重建。
- `replication_concurrency_test` 修复后 TSan 40 次迭代全绿（0 race / 0 失败）；`TSAN_FLAKE_ANALYSIS.md`
  `logs/run_attempts.md` run3 记录的 “election failed” 是该用例在高负载 + TSan 慢速下的既有选举超时窗口，
  不在本次改动范围（本次低负载验证未复现），未改该文件。
