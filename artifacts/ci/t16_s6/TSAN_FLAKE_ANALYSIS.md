# TSan / ASan 阶段 flake 分析（`raft_p0_regression_test`）

> 结论：**不是 S6 引入的缺陷**。失败断言在 `test/replica/raft_p0_regression_test.cpp:197`：
> `EXPECT_GT(peers.Transport()->append_calls, 0)`。它有两个既有问题：
> ① 断言窗口：`WaitUntil(role==LEADER)` 返回后立即读计数器，而 leader 首轮 `ReplicateOnce()`
> （`append_calls++` 所在）在 `StartElection()` 的 `SetRole(LEADER)` 之后才执行 → 存在“角色已可见、
> 首个 AppendEntries 尚未发出”的合法窗口；sanitizer 把该窗口放大，偶发读到 0。
> ② TSan 报的 data race 在**测试替身**里：`src/include/replication/in_memory_raft_transport.h:30`
> `append_calls++` 是非原子 `int`，raft 线程写、测试主线程在 `:196-197` 直接读。
> 这两个文件 S6 均未改动（mtime 11-27 11:00 / 11-26 23:40，早于 R6_before=18:17）；S6 的 4 文件
> diff 不含它们。且 T16 验收要求既有测试文件 SHA256 与基线一致，不能在 S6 内顺手改测试。

## 1. 两次全量 ci.sh 的失败点（均为同一测试、不同 sanitizer 阶段）

| 运行 | 结果 | 唯一失败阶段 | 失败内容 |
|---|---|---|---|
| full run1（18:37–18:59） | FAILED（13 绿 / 1 红） | `tsan` | `WARNING: ThreadSanitizer: data race` + `raft_p0_regression_test.cpp:197 Failure`（`actual: 2 vs 0`）；其余 37 个 target TSan 日志 0 warning |
| full run2（19:12–19:25） | FAILED（13 绿 / 1 红） | `asan` | 同一行断言失败 `raft_p0_regression_test.cpp:197 ... actual: 2 vs 0`（ASan 不报数据竞争，只有断言失败）；**tsan 阶段本次 `ok (0 races)`** |
| full run3 | 见 `logs/ci_full.log` / `SUMMARY.md` | — | — |

两次失败分别落在 TSan / ASan 两个不同阶段，说明不是“某个 sanitizer 下的真实产品竞态”，
而是同一测试断言的**时序窗口**（ASan 不检测竞争，却在同一行失败，直接证明失败原因是时序而非竞争检测）。

run2 归档证据：`logs/tmp_full_run2/ci_asan_raft_p0_regression_test.log`
（`logs/tmp_full_run2/` 共 164 个 stage 日志：base/asan/tsan/ubsan/valgrind/coverage）。

## 2. 复现率（同一 sanitizer 二进制重复跑）

| 场景 | 结果 |
|---|---|
| build-tsan × 20（当前 after 码） | 4/20 出现 TSan warning + 断言失败（run 3/4/13/16） |
| build-tsan × 10（after 码，低负载） | 1/10 |
| build-tsan × 15（after 码，低负载） | 1/15 |
| build-asan × 15（after 码） | 0/15 |
| build-linux（无 sanitizer） | 0/20+（quick/full CI 的 unit tests 阶段始终 PASS） |

失败日志见 `logs/tsan_flake/`、`logs/tsan_repro/`、`logs/sanitizer_flake/`。
失败日志中同时可见：`Previous write of size 4 ... InMemoryRaftTransport::SendAppendEntries` /
`Read of size 4 ... main thread`，地址是主线程栈上的 `AlwaysOnlinePeers` 成员。

## 3. S6 前后目标码比较（排除“S6 改变了算法代码”）

用 build-tsan 的编译参数（`-fsanitize=thread -g -O1 -O2 -DNDEBUG`）分别编译 R6_before / R6_after
的 `raft_node.cpp`、`tcp_transport.cpp`，比较 `.o` 符号尺寸（脚本 `codegen_ab.sh`，
结果 `logs/codegen_ab/`）：

- `raft_node.o`：**所有非构造/析构符号尺寸逐字不变**；差异仅为 `RaftCore::RaftCore()`/
  `~RaftCore()`（before 为独立符号 2114B/652B）在 after 里被内联进
  `RaftNode::RaftNode()`（+1850B/+1835B）——即字段初始化/析构代码只是从独立函数移进
  构造函数，语义与顺序不变。
- `tcp_transport.o`：删除的 10 个私有一行转发符号（各 45–74B）之外，仅
  `ReplicaServer::~ReplicaServer()`（-144B，RaftNode 析构内联位置变化）；
  `TcpTransport::InstallSnapshotChunk`（-92B/+1B，编译单元内代码布局/`.cold` 划分差异）。
- `.rodata` 段逐字节一致；全仓源码非注释代码行在 S6 前后只差“结构声明行 + `log_→bound_log_`
  改名”（`verify_s6.py` §3）。

→ S6 只改字段归属/注释/死转发，不改变 Raft 算法路径的指令流，不构成该 flake 的机理。

## 4. 负载因素

本机是 16 核 WSL2，且同时有其他 agent 的构建/测试在跑：run2 期间 `/proc/loadavg` 采样为
`7.62 4.41 4.42`；run2 结束时 1 分钟负载仍有 1.99，5/15 分钟均值 4.57/4.70。
sanitizer 阶段对时序抖动敏感，高负载会显著提高该断言窗口的命中率。
失败批次（run1 的 TSan、run2 的 ASan、after 首批 4/20）均与高负载时段重合。

## 5. 建议（不在 S6 写范围）

该 flake 的正确修法在测试/测试替身（T16 之外的后续小任务）：
1. `InMemoryRaftTransport` 的 `append_calls` / `vote_calls` / `snapshot_calls` 改为 `std::atomic<int>`；
2. 把 `EXPECT_GT(append_calls, 0)` 改成 `WaitUntil([&]{ return peers.Transport()->append_calls > 0; }, 1000)`
   （与同测试其它断言风格一致）。

本次 S6 不改动上述文件以避免越界与“既有测试 SHA 变化”。
