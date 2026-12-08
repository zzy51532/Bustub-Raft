# BusTub + Raft 5 分钟演示 · 运行记录

- 结果: **PASS**（exit_code=0）
- 场景: `sql_checks`
- 开始: 2026-12-08T19:46:39+08:00
- 总耗时: 4.09 s
- 断言: 27/27 通过
- 平台: Linux 6.18.40.1-microsoft-standard-WSL2 x86_64
- 现场: `/tmp/bustub-demo-Le3asZ3c`（已清理）

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 1.10s | leader=node0 term=2 commit=1;  |
| 2 | sql_txn_read | PASS | 0.59s | rows=COUNT=3 SUM=201 follower=3; apply_lag=all_nodes=1;  |
| 3 | failover | PASS | 1.71s | failover=new_leader=node1 term=3 count=8; apply_lag=all_nodes=1;  |
