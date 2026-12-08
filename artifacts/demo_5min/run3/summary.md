# BusTub + Raft 5 分钟演示 · 运行记录

- 结果: **PASS**（exit_code=0）
- 场景: `all`
- 开始: 2026-12-01T16:54:51+08:00
- 总耗时: 11.17 s
- 断言: 83/83 通过
- 平台: Linux 6.18.40.1-microsoft-standard-WSL2 x86_64
- 现场: `/tmp/bustub-demo-jcXK9BcE`（已清理）

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 0.96s | node_pids=node0=3673 node1=3675 node2=3677; node0_readyz=ready (HTTP 200); node1_readyz=ready (HTTP 200); node2_readyz=ready (HTTP 200); leader=node0 term=2 com |
| 2 | sql_write | PASS | 0.22s | rows=COUNT(*)=10 SUM(v)=45; wait_log=ok log>=12; leader_metrics=commit=12 applied=12 apply_lag=0;  |
| 3 | failover | PASS | 1.71s | leader_before=node0 follower=node1 term=2; follower_restart_readyz=ready (HTTP 200); follower_catchup=ok log>=17; failover=new_leader=node1 term=3 failover=636m |
| 4 | snapshot_pitr | PASS | 6.71s | before_snapshot=COUNT=15 SUM=105 leader=node1; snapshot=index=18 term=3 bytes=139614; archive_meta=index=18 term=3 bytes=139614 crc=a7eaf438; after_post_writes= |
| 5 | metrics_boundary | PASS | 1.36s | restored_readyz=readyz=ready /healthz=ok (HTTP 200) raft_snapshot_index=18; archive=last_snapshot_index=18 lag_seconds=0 failures=0; fence=rc=2 readyz_ever=0 lo |
