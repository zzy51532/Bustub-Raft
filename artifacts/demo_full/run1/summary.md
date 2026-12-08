# BusTub + Raft 5 分钟演示 · 运行记录

- 结果: **FAIL**（exit_code=1）
- 场景: `full`
- 开始: 2026-12-08T19:41:05+08:00
- 总耗时: 16.02 s
- 断言: 92/95 通过
- 平台: Linux 6.18.40.1-microsoft-standard-WSL2 x86_64
- 现场: `/tmp/bustub-demo-aNqqz3lI`（保留）

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 0.67s | node_pids=node0=491 node1=493 node2=495; node0_readyz=ready (HTTP 200); node1_readyz=ready (HTTP 200); node2_readyz=ready (HTTP 200); leader=node1 term=2 commit |
| 2 | sql_write | PASS | 3.69s | rows=COUNT(*)=10 SUM(v)=45; wait_log=ok log>=12; leader_metrics=commit=12 applied=12 apply_lag=0;  |
| 3 | failover | PASS | 3.35s | leader_before=node1 follower=node2 term=2; follower_restart_readyz=ready (HTTP 200); follower_catchup=ok log>=17; failover=new_leader=node2 term=3 failover=631m |
| 4 | sql_txn_read | PASS | 2.06s | txn_rows=COUNT=3 SUM=201 follower=3; apply_lag=all_nodes=1;  |
| 4 | snapshot_pitr | FAIL | 4.69s | before_snapshot=COUNT=15 SUM=105 leader=node2; snapshot=index=27 term=3 bytes=139903; archive_meta=index=27 term=3 bytes=139903 crc=22017310; after_post_writes= |
| 5 | metrics_boundary | PASS | 0.99s | restored_readyz=readyz=ready /healthz=ok (HTTP 200) raft_snapshot_index=27; archive=last_snapshot_index=27 lag_seconds=0 failures=0; fence=rc=2 readyz_ever=0 lo |

## 失败断言

| STEP | ASSERTION | EXPECTED | ACTUAL |
|---|---|---|---|
| 4 | restored_count_18 | `18` | `6` |
| 4 | restored_sum_153 | `153` | `351` |
| 4 | restored_rows_exact | `0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17` | `15,16,17,100,101,102` |
