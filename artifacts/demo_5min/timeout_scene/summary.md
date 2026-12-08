# BusTub + Raft 5 分钟演示 · 运行记录

- 结果: **TIMEOUT**（exit_code=3）
- 场景: `all`
- 开始: 2026-12-01T16:55:12+08:00
- 总耗时: 2.77 s
- 断言: 28/28 通过
- 平台: Linux 6.18.40.1-microsoft-standard-WSL2 x86_64
- 现场: `/tmp/bustub-demo-iUFcCsJ7`（保留）

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 0.57s | node_pids=node0=6330 node1=6332 node2=6334; node0_readyz=ready (HTTP 200); node1_readyz=ready (HTTP 200); node2_readyz=ready (HTTP 200); leader=node0 term=2 com |
| 2 | sql_write | PASS | 0.30s | rows=COUNT(*)=10 SUM(v)=45; wait_log=ok log>=12; leader_metrics=commit=12 applied=12 apply_lag=0;  |
| 3 | failover | PASS | 1.72s | leader_before=node0 follower=node1 term=2; follower_restart_readyz=ready (HTTP 200); follower_catchup=ok log>=17; failover=new_leader=node1 term=3 failover=638m |
