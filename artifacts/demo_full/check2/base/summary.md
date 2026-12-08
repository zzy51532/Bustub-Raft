# BusTub + Raft 5 分钟演示 · 运行记录

- 结果: **PASS**（exit_code=0）
- 场景: `all`
- 开始: 2026-12-08T19:54:48+08:00
- 总耗时: 12.07 s
- 断言: 84/84 通过
- 平台: Linux 6.18.40.1-microsoft-standard-WSL2 x86_64
- 现场: `/tmp/bustub-demo-Vt3dyY59`（已清理）

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 0.99s | node_pids=node0=7575 node1=7577 node2=7579; node0_readyz=ready (HTTP 200); node1_readyz=ready (HTTP 200); node2_readyz=ready (HTTP 200); leader=node0 term=2 com |
| 2 | sql_write | PASS | 0.39s | rows=COUNT(*)=10 SUM(v)=45; wait_log=ok log>=12; leader_metrics=commit=12 applied=12 apply_lag=0;  |
| 3 | failover | PASS | 1.69s | leader_before=node0 follower=node1 term=2; follower_restart_readyz=ready (HTTP 200); follower_catchup=ok log>=17; failover=new_leader=node1 term=3 failover=595m |
| 4 | snapshot_pitr | PASS | 7.29s | before_snapshot=COUNT=15 SUM=105 leader=node1; snapshot=index=18 term=3 bytes=139614; archive_meta=index=18 term=3 bytes=139614 crc=21230c47; after_post_writes= |
| 5 | metrics_boundary | PASS | 1.42s | restored_readyz=readyz=ready /healthz=ok (HTTP 200) raft_snapshot_index=18; archive=last_snapshot_index=18 lag_seconds=0 failures=0; fence=rc=2 readyz_ever=0 lo |
