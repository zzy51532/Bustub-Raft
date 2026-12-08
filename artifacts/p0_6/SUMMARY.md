# P0-6 证据汇总（`artifacts/p0_6/`）

> 依据：[`docs/整合/37`](../../docs/整合/37_未完成项优先级与执行计划.md) §2 **P0-6
> backup/PITR 严格 FENCE 后复验**；完成报告：[`REPORT.md`](REPORT.md)。
> 约束：不改 wire / disk 25 / 61 API，不触碰 `build/`；严格 FENCE 不弱化。

## 结果总览

| 组 | 结果 | 日志 |
|---|---|---|
| 真实 3 节点 → 快照 → `file://` 对象存储归档 → 备份恢复 → PITR `--target-index`/`--target-time` → 重启 Query（63 项断言 × 2 轮） | **PASS 63/63 ×2**，wall 13 s / 11 s | [`logs/verify_pitr_1.log`](logs/verify_pitr_1.log) / [`logs/verify_pitr_2.log`](logs/verify_pitr_2.log) |
| `verify_backup.sh` ×10 | **10/10 PASS**，合计 20720 ms | [`logs/verify_backup_01.log`](logs/verify_backup_01.log) … `_10.log` |
| `pitr_test.py`（15 用例） | **15/15 PASS** | [`logs/pitr_test.log`](logs/pitr_test.log) |
| `pitr_cli_e2e.py`（7 用例，`file://` 归档） | **7/7 PASS** | [`logs/pitr_cli_e2e.log`](logs/pitr_cli_e2e.log) |
| `recovery_e2e_test` | **5 passed / 1 skipped（按设计）/ 0 failed** | [`logs/recovery_e2e.log`](logs/recovery_e2e.log) |
| C4 严格 FENCE 后备份脚本 HST1 合法性（正例 + 缺 HST/term 回退负例） | **PASS** | [`logs/c4_hst1.log`](logs/c4_hst1.log) |
| `verify_dir1.sh --static-only`（61 API / disk 25 / wire / readyz / CI） | **PASS=6 FAIL=0** | [`logs/verify_dir1_static.log`](logs/verify_dir1_static.log) |
| WSL 串行构建 `cmake --build build-linux -j16` | **20/20，26.43 s，exit 0** | [`logs/build.log`](logs/build.log) |

**产品侧失败：0。** P0-6 期间只改了两个脚本：新增
[`scripts/linux/verify_pitr.sh`](../../scripts/linux/verify_pitr.sh)（真实 3 节点 e2e）+
给 [`scripts/linux/verify_backup.sh`](../../scripts/linux/verify_backup.sh) 追加"启动前 HST1
留档 + 逐字节断言"（仅强化，不改恢复语义）。`pitr_test.py` / `pitr_cli_e2e.py` /
`pitr_restore.sh` / `pitr_truncate_wal.py` 未改动。

改动前脚本备份：`C:\Users\Administrator\AppData\Local\Temp\p0_6_backup\`（含
`verify_backup.sh` 原版、改动后版本、`verify_backup.sh.diff`、`SHA256SUMS`；同 diff 副本见
[`verify_backup.sh.diff`](verify_backup.sh.diff)）。

## 关键数字

- 快照：`index=12 term=2`（`state_bytes=139539`）；快照后写 10..14 → WAL `last_index=17`。
- WAL（对象存储 `p06/wal/`）：`records=17 first_index=1 last_index=17 total_bytes=1554`。
- PITR 目标：`--target-index=15`（= 快照后第 3 条 INSERT 的记录）；
  `records_replayed=3`、`last_wal_index=15`（16/17 被精确裁掉）。
- 恢复 Query（`bustub-replica`，SQL）：快照恢复 **10 行 / SUM 45**；index/time 恢复 **13 行 /
  SUM 78**（行集合精确 `0..12`）；崩溃重启后一致。
- term 不回退：HST1（恢复时刻）`term=2 == snapshot_term`、`voted_for=-1`；启动后 `raft_term`
  2→3；崩溃重启 3→4。
- FENCE 负例：缺 HST1 / HST1 `term=1`（< snapshot_term=2）均被拒绝启动（`term_fence`）。

## 复跑

```bash
cmake --build build-linux -j16            # WSL 串行构建
bash scripts/linux/verify_pitr.sh         # 真实 3 节点 + file:// 归档 + PITR + 重启 Query
bash artifacts/p0_6/run_p0_6_tests.sh     # backup×10 + PITR 15 + PITR CLI 7 + recovery_e2e
bash artifacts/p0_6/check_c4_hst1.sh      # C4 严格 FENCE 后 HST1 合法性（正例+负例）
bash artifacts/p0_6/collect_evidence.sh   # 一次性重收集 verify_pitr×2 + c4 + 静态门禁日志
```

## 边界（详见 [`REPORT.md`](REPORT.md) §7）

- WAL 归档口径为"活动段永不归档"：本 e2e 单段未轮转，停机后按 GC 语义把真实 WAL 段 +
  timeline 放入 `archive-dir`，再由生产 `--archive-now` 上传 `file://`（真实产物、无 mock）。
- `bustub-pitr --state-machine` 只接受 `kv|log`（仅元数据）；SQL 恢复必须用 `bustub-replica`
  启动（`replicationd` 只有 kv/log 状态机）。
- 对象存储仅 `file://` 本地 adapter（S3/MinIO 属 P1-2）；`verify_pitr.sh` 暂未接入 `ci.sh`；
  `recovery_e2e` 的 1 skipped 是 harness-only 用例（按设计）。
