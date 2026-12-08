# BusTub + Raft 5 分钟演示 · 运行记录

- 结果: **FAIL**（exit_code=1）
- 场景: `all`
- 开始: 2026-12-08T19:47:26+08:00
- 总耗时: 11.12 s
- 断言: 81/83 通过
- 平台: Linux 6.18.40.1-microsoft-standard-WSL2 x86_64
- 现场: `/tmp/bustub-demo-Rz02aGHS`（保留）

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 0.58s | node_pids=node0=507 node1=509 node2=511; node0_readyz=ready (HTTP 200); node1_readyz=ready (HTTP 200); node2_readyz=ready (HTTP 200); leader=node0 term=3 commit |
| 2 | sql_write | PASS | 0.26s | rows=COUNT(*)=10 SUM(v)=45; wait_log=ok log>=12; leader_metrics=commit=12 applied=12 apply_lag=0;  |
| 3 | failover | FAIL | 1.84s | leader_before=node0 follower=node1 term=3; follower_restart_readyz=ready (HTTP 200); follower_catchup=ok log>=17; failover=new_leader=node1 term=4 failover=634m |
| 4 | snapshot_pitr | FAIL | 6.70s | before_snapshot=COUNT=14 SUM=95 leader=node1; snapshot=index=18 term=4 bytes=139599; archive_meta=index=18 term=4 bytes=139599 crc=345d611a; after_post_writes=C |
| 5 | metrics_boundary | PASS | 1.45s | restored_readyz=readyz=ready /healthz=ok (HTTP 200) raft_snapshot_index=18; archive=last_snapshot_index=18 lag_seconds=0 failures=0; fence=rc=2 readyz_ever=0 lo |

## 失败断言

| STEP | ASSERTION | EXPECTED | ACTUAL |
|---|---|---|---|
| 3 | count_15_after_failover | `15` | `14` |
| 4 | restored_rows_exact | `0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16` | `0,1,2,3,4,5,6,7,8,9,11,12,13,14,14,15,16` |
