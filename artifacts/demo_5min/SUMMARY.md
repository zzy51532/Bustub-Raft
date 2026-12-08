# BusTub + Raft 5 分钟演示 · 连续 3 次验收记录（--ci 真实输出）

日期：2026-12-01（Asia/Shanghai）
环境：WSL2 Ubuntu / x86_64；随机空闲端口（不占用 19101/19301 等固定端口）

## 验收口径

- 每次运行命令：`bash scripts/demo/showcase_system.sh --ci --out artifacts/demo_5min/run<N>`
- `run<N>.json` = 该次 **stdout**（`--ci` 只输出一行 JSON，可直接 `json.loads`）；
- `run<N>.log` = 该次 **stderr**（人类可读的 动作/观察/断言/结论，不是验收数据源）；
- 下表结果全部由 `run<N>.json` 解析，`ok = result==PASS && failures==[] && 5 steps 全 ok && rc==0`。

## 3 次全流程

| run | rc | result | exit_code | 断言 | steps | 运行耗时 | wall | stdout JSON | 残留(进程/目录) |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 0 | **PASS** | 0 | 83/83 | 5 | 11.21 s | 11.79 s | 可解析 | processes=0 tmp_dirs=0 |
| 2 | 0 | **PASS** | 0 | 83/83 | 5 | 11.13 s | 11.74 s | 可解析 | processes=0 tmp_dirs=0 |
| 3 | 0 | **PASS** | 0 | 83/83 | 5 | 11.17 s | 11.74 s | 可解析 | processes=0 tmp_dirs=0 |

> 5 分钟上限：三次 wall 均远低于 300 s（见上表）。

## 失败注入（--inject-fail pitr）

- 结果：`FAIL`，exit_code=1，失败断言 2 条
- 失败步骤：step4（snapshot_pitr）断言 `pitr_restore_rc0`
- 期望/实际：`0` / `4`
- 现场保留：`True`，原目录 `/tmp/bustub-demo-kii9wk2h`，副本 `fail_inject_scene/`
- stdout 可解析：是（fail_inject.json）；残留：processes=0 tmp_dirs=0

## 超时保护（--deadline 1）

- 结果：`TIMEOUT`，exit_code=3，已完成步骤 3 个
- 现场保留：`True`，原目录 `/tmp/bustub-demo-iUFcCsJ7`，副本 `timeout_scene/`
- stdout 可解析：是（timeout.json）；残留：processes=0 tmp_dirs=0

## 每步耗时与证据（来自 run<N>.json）

### run1

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 0.97 s | node_pids=node0=508 node1=510 node2=512; node0_readyz=ready (HTTP 200); node1_readyz=ready (HTTP 200); node2_r |
| 2 | sql_write | PASS | 0.32 s | rows=COUNT(*)=10 SUM(v)=45; wait_log=ok log>=12; leader_metrics=commit=12 applied=12 apply_lag=0;  |
| 3 | failover | PASS | 1.71 s | leader_before=node0 follower=node1 term=2; follower_restart_readyz=ready (HTTP 200); follower_catchup=ok log>= |
| 4 | snapshot_pitr | PASS | 6.65 s | before_snapshot=COUNT=15 SUM=105 leader=node1; snapshot=index=18 term=3 bytes=139614; archive_meta=index=18 te |
| 5 | metrics_boundary | PASS | 1.35 s | restored_readyz=readyz=ready /healthz=ok (HTTP 200) raft_snapshot_index=18; archive=last_snapshot_index=18 lag |

### run2

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 0.98 s | node_pids=node0=2090 node1=2092 node2=2094; node0_readyz=ready (HTTP 200); node1_readyz=ready (HTTP 200); node |
| 2 | sql_write | PASS | 0.22 s | rows=COUNT(*)=10 SUM(v)=45; wait_log=ok log>=12; leader_metrics=commit=12 applied=12 apply_lag=0;  |
| 3 | failover | PASS | 1.50 s | leader_before=node0 follower=node1 term=2; follower_restart_readyz=ready (HTTP 200); follower_catchup=ok log>= |
| 4 | snapshot_pitr | PASS | 7.26 s | before_snapshot=COUNT=15 SUM=105 leader=node1; snapshot=index=18 term=3 bytes=139614; archive_meta=index=18 te |
| 5 | metrics_boundary | PASS | 0.69 s | restored_readyz=readyz=ready /healthz=ok (HTTP 200) raft_snapshot_index=18; archive=last_snapshot_index=18 lag |

### run3

| STEP | NAME | RESULT | TIME | EVIDENCE |
|---|---|---|---|---|
| 1 | start_cluster | PASS | 0.96 s | node_pids=node0=3673 node1=3675 node2=3677; node0_readyz=ready (HTTP 200); node1_readyz=ready (HTTP 200); node |
| 2 | sql_write | PASS | 0.22 s | rows=COUNT(*)=10 SUM(v)=45; wait_log=ok log>=12; leader_metrics=commit=12 applied=12 apply_lag=0;  |
| 3 | failover | PASS | 1.71 s | leader_before=node0 follower=node1 term=2; follower_restart_readyz=ready (HTTP 200); follower_catchup=ok log>= |
| 4 | snapshot_pitr | PASS | 6.71 s | before_snapshot=COUNT=15 SUM=105 leader=node1; snapshot=index=18 term=3 bytes=139614; archive_meta=index=18 te |
| 5 | metrics_boundary | PASS | 1.36 s | restored_readyz=readyz=ready /healthz=ok (HTTP 200) raft_snapshot_index=18; archive=last_snapshot_index=18 lag |

## 结论

- 3 次 `--ci` 全流程：3/3 次 `result=PASS`、exit_code=0、stdout JSON 可解析、0 断言失败。
- 失败注入：`result=FAIL`、exit_code=1、失败断言与现场目录已留档；超时保护：`result=TIMEOUT`、exit_code=3、现场已留档。
- 每轮结束与最终自检：`pgrep -f 'bustub-replica.*bustub-demo'` 为空、`/tmp/bustub-demo-*` 无残留。

原始证据：`run{1,2,3}.json/.log/.time`、`run{1,2,3}/demo.json`、`run{1,2,3}/summary.md`、`fail_inject*`、`timeout*`、`_t/acceptance.log`。
