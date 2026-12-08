# 全功能模拟验收记录

命令：`bash scripts/demo/showcase_full.sh --ci --out artifacts/demo_full/check<N>`

| run | base | sql | 合计 |
|---|---|---|---|
| 1 | PASS 84/84 | PASS 27/27 | PASS |
| 2 | PASS 84/84 | PASS 27/27 | PASS |

两套合计：**84 + 27 = 111 断言**；两次均 PASS。

说明：`showcase_full.sh` 先跑 `showcase_system.sh`（5 幕），再跑 `sql_raft_checks.sh`（事务/follower 读/故障切换）。
