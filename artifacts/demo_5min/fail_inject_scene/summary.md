# BusTub + Raft 5 分钟演示 · 运行记录

- 结果: **FAIL**（exit_code=1）
- 场景: `all`
- 开始: 2026-12-01T16:55:02+08:00
- 总耗时: 8.62 s
- 断言: 46/48 通过
- 平台: Linux 6.18.40.1-microsoft-standard-WSL2 x86_64
- 现场: `/tmp/bustub-demo-kii9wk2h`（保留）
- 故障注入: `pitr`

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 0.54s | node_pids=node0=5254 node1=5256 node2=5258; node0_readyz=ready (HTTP 200); node1_readyz=ready (HTTP 200); node2_readyz=ready (HTTP 200); leader=node0 term=2 com |
| 2 | sql_write | PASS | 0.21s | rows=COUNT(*)=10 SUM(v)=45; wait_log=ok log>=12; leader_metrics=commit=12 applied=12 apply_lag=0;  |
| 3 | failover | PASS | 1.88s | leader_before=node0 follower=node1 term=2; follower_restart_readyz=ready (HTTP 200); follower_catchup=ok log>=17; failover=new_leader=node1 term=3 failover=642m |
| 4 | snapshot_pitr | FAIL | 5.81s | before_snapshot=COUNT=15 SUM=105 leader=node1; snapshot=index=18 term=3 bytes=139614; archive_meta=index=18 term=3 bytes=139614 crc=7d9d66a6; after_post_writes= |

## 失败断言

| STEP | ASSERTION | EXPECTED | ACTUAL |
|---|---|---|---|
| 4 | pitr_restore_rc0 | `0` | `4` |
| 4 | fatal_4 | `no fatal` | `bustub-pitr 恢复失败（退出码 4，见 /tmp/bustub-demo-kii9wk2h/pitr.log）` |
