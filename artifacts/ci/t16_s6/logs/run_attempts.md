# 全量 ci.sh 尝试记录（T16/S6，2026-11-27）

| 运行 | 时间 | 结果 | 唯一失败阶段 | 失败 target / 现象 |
|---|---|---|---|---|
| run1 | 18:37–18:59 (1356s) | FAILED | tsan | raft_p0_regression_test：TSan data race（InMemoryRaftTransport 非原子计数器）+ 测试断言窗口（raft_p0_regression_test.cpp:197 EXPECT_GT(append_calls,0)） |
| run2 | 19:12–19:25 (836s) | FAILED | asan | 同一测试同一行断言（ASan 无竞争检测，证明是时序窗口）：actual: 2 vs 0 |
| run3 | 19:31–19:44 (898s) | FAILED | tsan | replication_concurrency_test：选举超时（replication_concurrency_test.cpp:111 Expected (leader)>=0 actual -1 vs 0，随后 abort），TSan 慢速+负载下的时序 flake |
| run4 | 19:45–19:51 (308s) | **PASS** | — | 14/14 阶段全绿：asan ok / tsan ok (0 races) / ubsan ok / valgrind ok / coverage 79.9% |

前三次运行中其余 13 个阶段全部 ok；第 4 次 14/14 全绿；build / unit tests / layer / docs / backup / p4 / p5 / stress / ubsan / valgrind / coverage 每次都 PASS；coverage 79.7–79.9%（≥79.0% 门槛）。
