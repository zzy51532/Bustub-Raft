# 03 日终对账与 PITR

> 本文记录极简电商演示 **Act 4/6（日终对账 + “错误批次 → PITR 恢复”收尾幕；早期开发阶段为 Step 8）** 的脚本口径、复现方式、实测结果与边界。
> 结论先行：新增单命令脚本 [showcase_ecommerce_pitr.py](../../scripts/demo/showcase_ecommerce_pitr.py) 在真实本地 WSL2 三节点集群上完成 **错误批次前快照归档 → 快照后注入 5 条错误事件 → `bustub-pitr` 按目标 index 恢复 → 独立恢复节点 SQL 对账 → 原集群未被原地回滚** 的闭环；主运行 **PASS 203/203**（耗时 30.1 s），独立重复运行同为 **PASS 203/203**。160 条计划内子集事件经对账：基线 `COUNT=160 / SUM(amount)=982345 / SUM(event_id)=12880 / SUM(order_id)=12154 / 退款 14 条、-10326`；错误批次后 `COUNT=165 / SUM(amount)=1160121 / SUM(event_id)=57895 / SUM(order_id)=57669 / 退款 15 条、-88103`；恢复节点回到基线全部数值且逐行等于计划子集、5 个错误 event_id 全部不存在；原三节点集群从自身数据目录重启后仍为 165 条（PITR 产出一个**恢复节点/数据库**，不是对原集群的自动回滚）。
>
> **必须如实说明的边界**：**完整 220 事件方案在“恢复”环节不可行**。全量 220 事件尝试（保留于 [pitr_20261226_114411](../../artifacts/ecommerce-showcase/pitr_20261226_114411/pitr_summary.json) 与 [pitr_20261226_115057](../../artifacts/ecommerce-showcase/pitr_20261226_115057/pitr_summary.json)）在活集群上通过 98/99 项检查（220 条基线、225 条错误状态、各 27/27 对账查询全部正确），唯一失败是 `bustub-replica --archive-now` 重开 215 行快照世代时以 `rc=-6` 中止并报 `bustub::Exception: Tuple ID out of range`。单节点探针表明本构建的 SQL 快照恢复 / WAL 尾部回放在 `order_events` 约 186 行以上（一个 BusTub table-heap page 边界）必然失败，**不改核心源码就无法恢复 220 行数据库**。因此交付脚本保留完整 220 行模型与账本的生成/校验，但 PITR 幕使用 `plan.csv` 的**确定性前 160 事件**（`event_id 1..160`，快照 155 行、错误批次后 165 行、恢复目标 160 行），远离该边界。详见 §2.2 与 [DIAGNOSTIC_NOTES.md](../../artifacts/ecommerce-showcase/pitr_20261226_114411/DIAGNOSTIC_NOTES.md)。

- 分支 / HEAD：`exp/http-server-io` / `ca66fdc33903f06bf89992e227240ea82f58cbd2`（未提交；本次只新增脚本、本文档与新 evidence，不改核心源码、既有脚本、CI 或既有文档/产物）。
- 环境：WSL2 `Linux 6.18.40.1-microsoft-standard-WSL2 x86_64`；Python `3.14.4`（脚本仅用标准库）；复用 `scripts/demo/ecommerce_startup_smoke.py` 的启动/清理/SQL/指标 helper 与 `bustub-sql-client` 的真实 SQL 执行（以模块方式 import，**不修改**）。
- 新增脚本：[scripts/demo/showcase_ecommerce_pitr.py](../../scripts/demo/showcase_ecommerce_pitr.py)。
- 主实测运行目录：[artifacts/ecommerce-showcase/pitr_20261226_121006/](../../artifacts/ecommerce-showcase/pitr_20261226_121006/pitr_summary.json)（`pitr_summary.json`、`pitr_report.md`、`model/`、`queries/`、`sql/`、`snapshot/`、`archive/`、`pitr/`、`nodes/`、`metrics/`、`cleanup.json`、`environment.json`）。
- 独立重复运行：[artifacts/ecommerce-showcase/pitr_20261226_121046/](../../artifacts/ecommerce-showcase/pitr_20261226_121046/pitr_summary.json)（同样 **PASS 203/203**）。
- 前置文档：[00_预检与订单模型.md](00_预检与订单模型.md)（表结构、SQL 子集、重复主键 fence 边界、220 事件账本）、[01_并发阶梯与服务端指标.md](01_并发阶梯与服务端指标.md)（220 事件全量写入与对账口径）、[02_并发故障与退款重放.md](02_并发故障与退款重放.md)（故障注入幕，与本幕互不依赖）。

## 1. 目的与意义

- **日终对账**：一天的订单事件（正金额订单 + 负金额退款）进入 `order_events` 后，用独立生成的期望账本核对 `COUNT`、净额、`SUM(event_id)`、`SUM(order_id)`、退款笔数/金额以及按 `order_kind`、按 `channel` 的分组汇总，并核对完整有序行集——只看总条数无法发现“金额错但条数对”的问题。
- **错误批次**：真实事故常来自“补数/重跑脚本配置错误”——一批计划外事件被写入数据库，表单上条数、金额、退款都在变化，单看数据库自身无法判断对错，只有与期望账本比对才会暴露。本幕在快照之后插入 5 条 `event_id 9001..9005` 的计划外事件（含 1 条指向不存在订单的退款），模拟这种已落库、需要通过恢复撤销的批次。
- **PITR（Point-in-Time Recovery）**：数据库按 Raft 日志顺序落盘；在发现错误批次后，利用**错误批次之前的快照 + 已归档 WAL** 恢复出一个等价于目标 index 时刻的数据库，而不是把整个原始集群“倒带”。本幕还重启原始集群，证明原数据目录仍是错误状态——恢复靠的是独立恢复节点，不是原地回滚。
- **收尾与可审计**：脚本把快照 MANIFEST/ARCHIVE_META 交叉校验、WAL 清单、`PITR_INFO`、恢复前 HST1 审计、恢复节点与原集群的全部 SQL 输出、各阶段耗时与清理结果写入 evidence，任何一步不符合预期都会让 `pitr_summary.json` 中对应 check 失败并以非 0 退出。

## 2. 场景与关键设计

### 2.1 流程

1. 运行 `ecommerce_order_model.py generate --seed 20261226 --profile smoke`，得到 220 行 `plan.csv` 与完整 `expected_ledger.json`（全量净额 `1473623`）。脚本校验全量账本与固定常量一致，并从 `plan.csv` 取**前 160 行（`event_id 1..160`）**作为 PITR 子集，按行重算子集账本并对固定常量复核；写出 `model/restore_subset_plan.csv` 与 `model/restore_subset_ledger.json`。
2. 在动态空闲端口上启动全新本地三节点 `bustub-replica`（`--archive-dir`、`--object-store-uri file://...`、`--archive-prefix ecommerce-pitr`、`--serve`），等 `/readyz`、三节点收敛；真实 `bustub-sql-client` 执行一次 `CREATE TABLE order_events(...)`（失败不重试）。
3. 逐条真实 SQL `INSERT` 装载子集前 155 条（每条一个新客户端进程、唯一 `event_id`、绝不重试），等待三节点收敛到 `commit = applied = CREATE index + 155`。
4. `raftctl --snapshot` 触发 leader 在线快照（主运行为 `snap-157`，term 2），核对本地 `MANIFEST`/`state.bin` 与 `last_index = 157`；等待运行期 ArchiveCoordinator 把该世代上传到 `file://` 对象存储的 `snapshots/snap-157/`，并交叉校验 `MANIFEST`、`ARCHIVE_META`、`state.bin` 的 index、term、字节数与 CRC32。
5. 装载子集剩余 5 条合法事件，三节点收敛到目标 index（主运行 `162`）。对基线数据库执行 27 项对账查询（6 项总计/退款 + 按 kind/channel 各 `COUNT`/`SUM` 共 18 项 + 2 项 `GROUP BY` + 1 项五列全行集按 `event_id` 排序比对），全部与子集账本逐项比对。
6. 写入 5 条错误事件（真实 SQL；`wrong_batch.sql` 与 `sql/wrong_inserts.jsonl` 留档）。错误批次经 Raft 提交，收敛到 index `167`。执行同一套 27 项对账（期望值 = 子集账本 + 错误增量的计算结果）并做 7 项错误 ID 存在性探针，确认数据库确实处于“比账本多 5 条、净额多 177776”的错误状态。
7. 停止写入并优雅停止三节点（验证无 marker 进程、6 个端口关闭）。按既有已验证 PITR 流程：把 leader 节点 `raft/` 下**真实 WAL 段 + `wal_timeline.jsonl`** 复制进该节点 `wal-archive/`（GC 语义播种），再运行 `bustub-replica ... --archive-now`，经生产归档路径上传 `<prefix>/wal/`；校验对象存储出现 `wal_archive.manifest`、`wal_timeline.jsonl`、`wal-*.log`，且 manifest `first_index <= snapshot+1`、`last_index >= 错误批次末尾 index`。
8. 执行 `bustub-pitr restore --object-store-uri ... --archive-prefix ecommerce-pitr --target-index 162 --out <restore_dir>`。校验 `PITR_INFO`：`restore_mode=snapshot+truncated_wal`、`snapshot_index=157`、`target_index=last_wal_index=162`、`records_replayed=5`、`segments_emitted=1`、`hard_state_term >= snapshot term`、`voted_for=-1`；校验输出布局完整；在启动恢复节点**之前**复制并解析根目录与 `raft/` 下的 HST1 文件（20 字节、magic/version/CRC 合法、term 不回退、`voted_for=-1`）。
9. 以独立数据目录与端口启动恢复目录为单节点 `bustub-replica`（SQL 状态机，`--wait-ms 15000 --serve`）；等待 `/readyz` 返回 200 `ready`，`/healthz` 返回 200 `ok`，节点日志无 `recovery_fence`/`term_fence`；读取 `/metrics` 记录 `raft_term`、`raft_snapshot_index=157`、`raft_apply_lag=0`。通过真实 `bustub-sql-client --ports <恢复端口>` 执行同一套 27 项对账，期望为子集账本；再做 6 项错误 ID 缺席探针（9001..9005 各自 `COUNT=0`、`event_id>=9001` 的 `COUNT=0`），并断言恢复行集哈希与基线相同。
10. 停掉恢复节点；从原数据目录重启原三节点集群（动态端口复用），等待收敛；再次执行 27 项对账与 7 项探针，期望为“子集账本 + 错误批次”，确认原集群仍为 165 条、未被 PITR 原地回滚。
11. 停止全部节点；按运行时目录 marker 扫描残留进程、检查 8 个端口全关闭、默认删除 `/tmp` 运行目录（`--keep` 保留）；写出 `pitr_summary.json`、`pitr_report.md` 与清理审计。退出码 0 当且仅当所有检查通过。

### 2.2 完整 220 事件为何失败、为何改用 160 事件前缀

**失败证据（真实保留，未编辑）**：

| 运行 | 启动 commit / DDL index | 快照 index（快照内行数） | 基线 index（220 条） | 错误批次末尾 index | 检查结果 | 失败点 |
|---|---|---|---|---|---|---|
| `pitr_20261226_114411` | 2 / 3 | 218（215 行） | 223 | 228 | FAIL 98/99 | `wal.archive_now_rc0`：`rc=-6`，`what(): Tuple ID out of range` |
| `pitr_20261226_115057` | 1 / 2 | 217（215 行） | 222 | 227 | FAIL 98/99 | 同上（独立复跑，`--keep`） |

- 两次运行中活集群部分全部通过：220/220 次计划 INSERT 成功；基线对账 27/27（`COUNT=220, SUM(amount)=1473623, SUM(event_id)=24310, SUM(order_id)=23104, 退款 20 / -28447`）；错误批次 5/5 成功；错误状态对账 27/27 且探针确认（`COUNT=225, SUM(amount)=1651399, SUM(event_id)=69325, SUM(order_id)=68619, 退款 21 / -106224`）。
- 失败发生在停机后运行 `--archive-now` 时：`ReplicaBuilder::Build` 先调用 `RecoverFromWal`，后者把最新 SQL 快照恢复进状态机；215 行快照恢复过程中抛出 `Tuple ID out of range` 并 `std::terminate`。WAL 尚未上传，因此 `bustub-pitr` 与恢复节点在失败运行中未执行。失败运行的原始 `archive/archive_now.stderr`、`pitr_summary.json`、`pitr_report.md` 均保留在各自目录。
- **排除 `.db` 文件因素**：把 `--archive-now` 的 `--db` 指向空白的 scratch BusTub 文件、仍使用真实 `--raft-data/--snapshot-dir/--archive-dir`，同样在 188 行以上快照时 `rc=-6`；事故点不是磁盘上的 `bustub.db`，而是 Build 阶段的快照恢复。

**单节点探针（临时目录，事后已删；记录见 [DIAGNOSTIC_NOTES.md](../../artifacts/ecommerce-showcase/pitr_20261226_114411/DIAGNOSTIC_NOTES.md)）**：建表后流式插入 N 行 → 快照 → 再插 3 行 → 停机播种 WAL → `--archive-now` → `bustub-pitr --target-index <snapshot+2>` → 启动恢复节点：

| 快照内行数 N | `--archive-now` | PITR restore | 恢复节点 `/readyz` + SQL 查询 | 恢复后行数 |
|---|---|---|---|---|
| 20、60、100、140、170、174、176、178、180、182、184 | rc=0，对象已上传 | rc=0 | 通过，`SELECT COUNT(*)` 正常 | N + 2 |
| 186 | rc=0，对象已上传 | rc=0 | **失败**：节点日志 `sql_fenced ... apply failed: Resource deadlock avoided`（回放 2 条 WAL 尾部记录、最终 188 行时 fence） | 188 |
| 188、190、200、215 | **rc=-6**，`Tuple ID out of range`，无对象上传 | 未到达 | 未到达 | — |

结论：本构建的 SQL 快照恢复/WAL 尾部回放在 `order_events` 约 **186 行**（五个 INT 列占满一个 BusTub table-heap page 的容量）以上必然失败；220 行方案无论怎样切分快照都无法被 `bustub-pitr` 恢复成可启动的节点，除非修改核心源码（不在本任务写入范围）。因此：

- 交付脚本仍生成并校验**完整 220 行** `plan.csv` / `expected_ledger.json`（校验值：`count=220, gross=1502070, refund=-28447, net=1473623, event_id_sum=24310, order_id_sum=23104, refund_count=20`），但 PITR 幕装载 `plan.csv` 前 160 行（`event_id 1..160`；子集账本 `count=160, gross=992671, refund=-10326, net=982345, event_id_sum=12880, order_id_sum=12154, refund_count=14`）。160 行在实测 184 行安全线以内，留有余量。
- 这是**工具/构建的容量边界**，不是对账或 PITR 语义的简化；恢复后的行集、退款、分组、错误 ID 缺席与逐行哈希均按完整口径验证。若要演示完整 220 行恢复，需要先修复 BusTub 表堆多页快照恢复（属于核心源码改动，本任务明确不做）。

### 2.3 为什么快照在 155 行而不是 160 行，以及错误批次

- `bustub-pitr restore --target-index N` 选择“index ≤ N 的最新归档快照”，并要求 `N > snapshot index`；若 `N` 等于快照 index 会以退出码 4 拒绝（`target<=snapshot`；恢复到快照点需用单独的 `--snapshot-index` 只恢复快照模式）。如果快照取在全部 160 行之后，就无法用 `--target-index` 恢复到 160；因此快照取在 155 行（index 157），最后 5 条合法事件在快照后写入并由 WAL 回放补到目标 index 162，实现真正的 `snapshot+truncated_wal` 恢复。
- 错误批次在基线之后写入（index 163..167），PITR 目标 162 之后不再回放，因此被截断。错误事件（均为计划外唯一整数 ID，SQL 正常接受；`order_kind`/`channel` 用合法取值）：

| event_id | order_id | order_kind | channel | amount |
|---|---|---|---|---|
| 9001 | 9101 | 1（normal） | 1（App） | 99999 |
| 9002 | 9102 | 1（normal） | 2（小程序） | 88888 |
| 9003 | 9103 | 5（refund） | 3（网页） | -77777 |
| 9004 | 9104 | 2（flash） | 4（客服后台） | 12345 |
| 9005 | 9105 | 1（normal） | 1（App） | 54321 |

错误批次相对基线的增量：`count +5`、`SUM(amount) +177776`、`SUM(event_id) +45015`、`SUM(order_id) +45515`、退款笔数 `+1`、退款金额 `-77777`。`9003` 指向不存在的订单 `9103`，故意违反订单模型的引用规则；数据库表没有外键，所以 SQL 接受它，只有与期望账本比对才会暴露问题。

## 3. 脚本用法

WSL2（仓库根目录，`build-linux/bin/{bustub-replica,bustub-sql-client,raftctl,bustub-pitr}` 已构建）：

```bash
python3 scripts/demo/showcase_ecommerce_pitr.py --seed 20261226 --timeout 60
```

| 参数 | 默认 | 说明 |
|---|---|---|
| `--seed` | `20261226` | 传给订单模型的种子；本幕固定校验该种子对应的已验证账本，其他值会以退出码 2 拒绝 |
| `--profile` | `smoke` | 订单模型 profile；当前模型只定义了 `smoke` |
| `--out-root` | `<repo>/artifacts/ecommerce-showcase` | 证据根目录；本次运行目录为 `<out-root>/pitr_<YYYYmmdd_HHMMSS>` |
| `--timeout` | `180` | 单步超时秒数（SQL/tool 调用与集群收敛等待） |
| `--keep` | 关 | 保留 `/tmp/ecommerce-showcase-pitr-*/` 运行目录（节点数据、对象存储、恢复目录）；默认验证并清理后删除 |
| `--ci` | 关 | **stdout 只输出一行紧凑 JSON**（`compact_summary`）；人类进度与报告走 stderr 与文件 |

退出码：**0 当且仅当所有检查通过**；断言/步骤失败为 1；参数或预检错误为 2。`--ci` 输出的单行 JSON 包含 `status`、`checks_passed/total`、`plan_row_count`、`restore_event_count`、`snapshot_index`、`target_index`、`wrong_index`、`records_replayed`、各阶段 `observed` 聚合、`cleanup_ok` 等字段。

输出结构（主运行）：

```text
artifacts/ecommerce-showcase/pitr_20261226_121006/
  pitr_summary.json / pitr_report.md       # 机器可读汇总 + 自动生成的英文报告
  wrong_batch.sql                          # 错误批次 INSERT 文本
  model/plan.csv expected_ledger.json      # 完整 220 行计划与账本
  model/restore_subset_plan.csv restore_subset_ledger.json  # 160 行子集计划与重算账本
  queries/{baseline,wrong,restored,original}.json            # 各阶段 27 项查询的解析值与期望值
  queries/{wrong_presence,restored_absent,original_presence}.json  # 错误 ID 探针
  sql/<phase>/<NN>_<label>.{stdout,stderr,json}              # 每条对账查询的原始输出
  sql/baseline_inserts.jsonl sql/wrong_inserts.jsonl         # 每条 INSERT 的原始结果
  snapshot/raftctl_snapshot.* snapshot_MANIFEST.txt ARCHIVE_META.txt
  snapshot/archived_MANIFEST.txt snapshot/archive_meta_check.txt
  archive/archive_now.* archive/wal_archive.manifest.txt archive/wal_timeline.jsonl
  pitr/pitr_restore.* pitr/PITR_INFO.txt pitr/PITR_WAL_META.txt
  pitr/hard_state.root.restore.bin pitr/hard_state.raft.restore.bin pitr/hst_prestart.json
  nodes/node_{0,1,2}.log nodes/restored_node.log nodes/original_restarted_node_{0,1,2}.log
  metrics/*.txt                            # 各阶段 /metrics 原始快照
  cleanup.json environment.json
```

## 4. 实测结果（主运行 `pitr_20261226_121006`）

### 4.1 总体

- 时间：`2026-12-26T12:10:06+08:00` → `12:10:36+08:00`，总耗时 **30119.5 ms**；**PASS 203/203** 项检查（`model.` 7、`baseline.` 30、`wrong.` 37、`snapshot.` 7、`wal.` 9、`pitr.` 14、`restored.` 44、`original.` 39、`cleanup.` 5、`cluster.` 7、`env.` 2、`ports.` 1、`ddl.` 1）。
- 模型：profile `smoke`、seed `20261226`；全量计划 220 行（`plan_sha256=6e4d440e...`，`ledger_sha256=c7f78dc1...`）；PITR 子集为前 160 行（`event_id 1..160`，子集行集 SHA-256 `78763c1b256db716e9275a57bda725502d8f4c716ba8fa7d1aaf27d1564bcae3`）。
- 运行进程：共 7 次节点启动（初始三节点 3 + 恢复节点 1 + 原集群重启 3），使用 8 个动态端口（集群 Raft `48609, 34249, 56851`、集群 metrics `42141, 47715, 40121`、恢复节点 `53773/58675`），全部已停止、端口全部关闭、`/tmp/ecommerce-showcase-pitr-m2lfmde2` 已删除，无残留进程。

### 4.2 基线 → 错误批次 → 恢复节点 → 原集群（重启后）

| 指标 | 目标期望（子集账本，event_id 1..160） | 基线库（index 162） | 错误批次库（index 167） | 恢复节点（目标 162） | 原集群 PITR 后重启（index 168） |
|---|---|---|---|---|---|
| `COUNT(*)` | 160 | 160 | 165 | **160** | 165 |
| `SUM(amount)` 净额 | 982345 | 982345 | 1160121 | **982345** | 1160121 |
| `SUM(event_id)` | 12880 | 12880 | 57895 | **12880** | 57895 |
| `SUM(order_id)` | 12154 | 12154 | 57669 | **12154** | 57669 |
| 退款笔数（kind=5） | 14 | 14 | 15 | **14** | 15 |
| 退款金额（kind=5） | -10326 | -10326 | -88103 | **-10326** | -88103 |
| 有序五列行集 | 子集计划 160 行 | 27/27 通过，行集完全一致，哈希 `78763c1b...` | 27/27 通过；= 子集计划 + 5 条错误行，哈希 `adcd6e52...` | **27/27 通过，行集完全一致，哈希 `78763c1b...`（与基线相同）** | 27/27 通过；= 子集计划 + 5 条错误行，哈希 `adcd6e52...` |
| 错误 ID 探针 | 0 | — | 7/7：9001..9005 各 1 条，`event_id>=9001` 共 5 条、金额合计 177776 | **6/6：9001..9005 各 `COUNT=0`，`event_id>=9001` 为 0** | 7/7：与错误批次一致 |

- 主运行恢复节点 `/metrics`：`raft_role=2`（LEADER）、`raft_term=3`、`raft_log_last_index=raft_commit_index=raft_last_applied=163`（目标 162 + 选举产生的 1 条 no-op）、`raft_snapshot_index=157`、`raft_snapshot_bytes=148543`、`raft_apply_lag=0`；`/readyz` HTTP 200 `ready`、`/healthz` HTTP 200 `ok`；节点日志无 fence 关键字。
- 原集群重启后收敛为 leader `node1`、term 3、`commit=applied=168`（错误末尾 167 + 1 条 no-op），`rollback_observed=no`。

### 4.3 按 `order_kind` / `channel` 对账

每格为 `COUNT / SUM(amount)`；四列观测值与目标期望逐项一致，且 `GROUP BY order_kind` / `GROUP BY channel` 结果与对应 `WHERE` 查询结果一致：

| 分组 | 键 | 目标期望 / 基线 | 错误批次 | 恢复节点 | 原集群 PITR 后重启 |
|---|---|---|---|---|---|
| order_kind | 1（normal） | 14 / 71744 | 17 / 314952 | 14 / 71744 | 17 / 314952 |
| order_kind | 2（flash） | 119 / 327254 | 120 / 339599 | 119 / 327254 | 120 / 339599 |
| order_kind | 3（presale） | 7 / 172495 | 7 / 172495 | 7 / 172495 | 7 / 172495 |
| order_kind | 4（bulk） | 6 / 421178 | 6 / 421178 | 6 / 421178 | 6 / 421178 |
| order_kind | 5（refund） | 14 / -10326 | 15 / -88103 | 14 / -10326 | 15 / -88103 |
| channel | 1（App） | 68 / 262736 | 70 / 417056 | 68 / 262736 | 70 / 417056 |
| channel | 2（小程序） | 47 / 242522 | 48 / 331410 | 47 / 242522 | 48 / 331410 |
| channel | 3（网页） | 32 / 172518 | 33 / 94741 | 32 / 172518 | 33 / 94741 |
| channel | 4（客服后台） | 13 / 304569 | 14 / 316914 | 13 / 304569 | 14 / 316914 |

### 4.4 Raft 索引、快照、归档与 PITR 元数据

| 位置 / 项目 | 观测值 |
|---|---|
| 启动共同 commit | 1（初始选举条目） |
| `CREATE TABLE` 后 | 2（只建表一次，未重试） |
| 子集前 155 条装载后 = 快照 index | **157**（term 2；155 + CREATE 2） |
| 子集最后 5 条装载后 = PITR 目标 target index | **162**（`last_wal_index=162`） |
| 错误批次 5 条后 | 167（`target + 5`） |
| 本地快照世代 | leader `node0` 的 `snap/snap-157`（`MANIFEST` + `state.bin`） |
| 归档快照校验 | `index=157 term=2 bytes=148543 crc=d823f0ad`（`state.bin` 字节数 148543，CRC32 `d823f0ad` 在 `MANIFEST`、`ARCHIVE_META`、实际文件三者间一致；快照归档等待 1403.6 ms） |
| WAL 播种 | leader 的真实段 `wal-000000001.log` + `wal_timeline.jsonl` 复制到 `node0/wal-archive/` |
| `--archive-now` | rc=0，46 ms；stderr 为空，stdout 尾行 `archive-now ok`（stdout 另含 `recovered snapshot=157 base=157 tail=10 ...`） |
| 对象存储 WAL | `wal/wal-000000001.log`（23139 字节）、`wal/wal_archive.manifest`、`wal/wal_timeline.jsonl`；manifest：`segment_count=1, first_index=1, last_index=167, total_bytes=23139`，timeline `7407` 字节 / `167` 条记录 |
| `bustub-pitr restore` | rc=0，`--target-index 162`；`restore_mode=snapshot+truncated_wal`；`snapshot_index=157, snapshot_term=2, target_index=162, target_term=2, last_wal_index=162, last_wal_term=2, records_replayed=5, segments_emitted=1, hard_state_term=2, voted_for=-1`；`state_machine=kv` 仅为工具元数据 |
| 恢复输出布局 | `snap/snap-157/{MANIFEST,state.bin}`、`raft/CURRENT` + 1 个 `wal-*.log`、根目录与 `raft/` 两个 HST1 文件、`PITR_INFO`、`PITR_WAL_META` 均存在 |
| 启动前 HST1 审计（两份相同） | 20 字节、magic/version/CRC 合法；`term=2 >= snapshot_term=2`；`voted_for=-1`（无符号 `4294967295`）；原样副本见 `pitr/hard_state.root.restore.bin`、`pitr/hard_state.raft.restore.bin` |
| 恢复节点启动 | `/readyz=ready`、`/healthz=ok`，术语 `raft_term=3 >= 2`，`raft_snapshot_index=157`，`apply_lag=0`；无 fence 日志 |

### 4.5 阶段耗时（主运行，仅描述本次）

| 阶段 | 耗时 (ms) | 说明 |
|---|---|---|
| setup | 11193.6 | 环境/二进制哈希采集（后台并行任务时更慢，不参与正确性判定） |
| model | 242.5 | 生成并校验 220 行计划/账本与 160 行子集账本 |
| cluster_start | 1071.8 | 启动三节点并等待 `/readyz` + 收敛 |
| ddl | 179.8 | `CREATE TABLE` + 收敛 |
| load_prefix | 2229.3 | 155 条逐条真实 SQL INSERT（本运行 leader 恰为客户端首先尝试的 node0） |
| prefix_converge | 126.2 | 三节点 `commit=applied=157, apply_lag=0` |
| snapshot | 48.1 | `raftctl --snapshot`（工具本身 26 ms） |
| snapshot_archive_wait | 1424.9 | 等待并交叉校验 `snap-157` 上传（实际等待 1403.6 ms） |
| load_tail | 54.9 | 5 条合法尾事件 |
| baseline_converge | 311.5 | 收敛到 162 |
| baseline_queries | 748.8 | 27 项基线对账查询 |
| wrong_batch | 61.3 | 5 条错误 INSERT |
| wrong_batch_converge | 129.0 | 收敛到 167 |
| wrong_queries | 1068.8 | 27 项错误状态对账 + 7 项存在性探针 |
| stop_cluster | 53.8 | 停止三节点并校验进程/端口 |
| wal_archive | 98.5 | 播种 WAL + `--archive-now` + 对象校验 |
| pitr_restore | 346.0 | 调用 `bustub-pitr` + 解析/校验 `PITR_INFO`、HST1（`bustub-pitr` 自身约 52 ms） |
| restored_node_start | 478.2 | 启动恢复节点至 `/readyz`、`/healthz` 与指标采集 |
| restored_queries | 1047.0 | 27 项恢复节点对账查询 |
| stop_restored_node | 52.9 | 停止恢复节点并校验端口关闭 |
| original_restart | 452.2 | 原三节点从原数据目录重启并收敛 |
| original_queries | 8614.2 | 原集群 27 项对账 + 7 项探针（重启后 leader 为 node1，而每个新 sql-client 先尝试列表首端口，未命中时每次有约 200 ms 退避） |
| stop_original_restarted | 54.5 | 停止重启的原节点并校验 |
| **合计** | **30119.5** | 端到端 30.1 s（阶段耗时之和 30087.8 ms + 尾部汇总/清理约 31.7 ms） |

耗时不用于性能比较：每个 `bustub-sql-client` 查询/写入是独立进程；若 leader 不是端口列表第一个节点，新进程首次请求被重定向后按客户端逻辑等待 200 ms，重复运行因此更长。

### 4.6 独立重复运行（`pitr_20261226_121046`，`--ci`）

- **PASS 203/203**，总耗时 `80482.3 ms`；stdout 恰为 1 行 JSON（`run_dir` 为 .../`pitr_20261226_121046`，`status=PASS`，`cleanup_ok=true`）。
- 相同结果：索引 `157 / 162 / 167`、`records_replayed=5`、`restore_mode=snapshot+truncated_wal`；基线、错误、恢复节点、原集群的全部计数/金额/分组与主运行完全一致；恢复行集哈希同为 `78763c1b...`；清理全部通过。
- 差异：本次快照 leader 为 `node1`，快照归档等待 902.5 ms、`--archive-now` 52 ms、`bustub-pitr` 66.7 ms；由于 leader 不是客户端首试端口，`load_prefix` 38.1 s、`baseline_queries` 6.6 s、`wrong_queries` 8.3 s、`original_queries` 8.5 s，总耗时增至 80.5 s（仍全部通过）。快照 `state.bin` 大小同为 148543 字节，但快照 CRC32 每次运行不同（主运行 `d823f0ad`、重复运行 `29064f1f`；快照状态内含运行相关的元数据字节），因此只断言同一次运行内 `MANIFEST`/`ARCHIVE_META`/`state.bin` 自洽，跨运行只比较行集与对账数值。

## 5. 清理核验

主运行（`cleanup.json` 与 `pitr_summary.json.cleanup`）：

- 7 个节点进程（初始 3 个 PID 499/500/501、恢复节点 PID 992、原集群重启 3 个 PID 1066/1067/1068）均经 `SIGTERM` 退出（`returncode=-15`，`kill_sent=false`，`stopped=true`）；`cleanup` 阶段按运行时目录 marker 再扫 `/proc`，残留为 `[]`。
- 8 个端口（`48609, 34249, 56851, 53773, 42141, 47715, 40121, 58675`）全部关闭（`open_ports_after=[]`）。
- `/tmp/ecommerce-showcase-pitr-m2lfmde2` 在确认无进程、无端口监听后删除（`runtime_removed=true`、`runtime_exists_after=false`、`temp_root ok=true`）；`--keep` 时保留供排查，但 WSL 重启会清空 `/tmp`（失败留档 `pitr_20261226_115057` 即遇到该情况，证据仍完整保存在 `artifacts/` 下）。
- 清理相关 5 项检查（`cleanup.nodes_stopped`、`cleanup.ports_closed`、`cleanup.no_leftover_processes`、`cleanup.runtime_dir_ok`、`cleanup.temp_root_ok`）全部通过。

## 6. 局限与边界

1. **恢复的是节点/数据库，不是原地回滚**：PITR 用归档快照 + WAL 产出一个目标 index 的独立数据库目录并用新端口启动；原三节点集群仍保留错误状态（实测重启后 165 条）。没有任何“在线把原集群全体倒带”的语义。
2. **行容量边界（本构建的硬限制）**：完整 220 行无法被该构建恢复。快照恢复/WAL 尾部回放在 `order_events` 约 186 行以上（一个 BusTub table-heap page）失败——186 行快照回放 2 条尾记录后 fence，188 行及以上快照在 `--archive-now` 的 Build 恢复阶段抛出 `Tuple ID out of range`。因此 PITR 幕只装载前 160 行（快照 155 行、错误状态 165 行）。若要恢复全部 220 行需修改核心源码，本任务未改；完整 220 行的活集群对账（98/99）已留档但仍**不是**一次成功的 220 行恢复。
3. **快照点早于基线 5 条**：`--target-index` 必须严格大于快照 index（否则退出码 4）；恢复到恰好快照点需 `--snapshot-index` 的 snapshot-only 模式。本幕故意在 155 行取快照、再写入最后 5 条合法事件，使目标 162 的恢复必须经过真实 WAL 回放；因此“恢复成功”验证的是 `snapshot+truncated_wal`，不是 snapshot-only。
4. **WAL 归档方式**：小集群 WAL 远未达到 64 MiB 轮转阈值，活动段不会自动归档；本脚本按已验证流程在停机后把 leader 的真实 `wal-*.log` 与 `wal_timeline.jsonl` 复制到 `wal-archive/`（GC 语义），再走生产 `--archive-now` 上传路径。WAL 对象、清单与时间线都是真实产物（非 mock），但未覆盖运行期自动 WAL 归档/轮转。
5. **单机 WSL2、短时功能演示**：三节点都在同一台 WSL2 主机上共享 CPU/磁盘/时钟；无并发写入（快照、归档、恢复期间均无写入），无故障注入，无跨主机/断电/网络分区。160 条子集 + 5 条错误事件的耗时不构成吞吐或性能结论。
6. **SQL 子集与写入约束**：只使用已验证的 SQL 形式（单行五列 INSERT、`COUNT(*)/SUM/WHERE/GROUP BY/ORDER BY`、多列 SELECT）；无通用事务/外键/约束语义，错误批次故意违反订单模型引用规则而数据库仍接受。重复主键 INSERT 配新请求会使节点 fence，因此所有 INSERT 顺序执行、绝不重试；错误批次使用计划外唯一 ID。
7. **PITR 元数据细节**：`PITR_INFO` 的 `state_machine=kv` 只是 `bustub-pitr` 工具元数据（其参数仅接受 `kv|log`），恢复字节来自 SQL 状态机，恢复节点用 `bustub-replica` 启动。`--target-time` 未在本幕使用，本幕演示的是按 Raft index 恢复。
8. **日志/工具输出**：每一步的原始 stdout/stderr、退出码与命令都写入 evidence；`pitr_summary.json` 中 `pitr.duration_ms` 等为单次观测，不是 SLA。

## 7. 复现命令

```bash
# 1) 端到端跑通并写出证据（默认 out-root = artifacts/ecommerce-showcase；退出码 0 即 PASS）
python3 scripts/demo/showcase_ecommerce_pitr.py --seed 20261226 --timeout 60

# 2) CI 模式：stdout 仅一行 JSON，进度/报告走 stderr 与文件
python3 scripts/demo/showcase_ecommerce_pitr.py --seed 20261226 --timeout 60 --ci

# 3) 保留 /tmp 运行目录（节点数据、对象存储、恢复目录）排查
python3 scripts/demo/showcase_ecommerce_pitr.py --seed 20261226 --timeout 60 --keep

# 4) 语法检查与文档检查（WSL2，仓库根目录）
PYTHONPYCACHEPREFIX=/tmp python3 -m py_compile scripts/demo/showcase_ecommerce_pitr.py
bash scripts/linux/lint_docs.sh
```

## 8. 证据索引（主运行 `pitr_20261226_121006`）

- 汇总与报告：[pitr_summary.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/pitr_summary.json)、[pitr_report.md](../../artifacts/ecommerce-showcase/pitr_20261226_121006/pitr_report.md)、[cleanup.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/cleanup.json)、[environment.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/environment.json)。
- 模型与子集账本：[plan.csv](../../artifacts/ecommerce-showcase/pitr_20261226_121006/model/plan.csv)、[expected_ledger.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/model/expected_ledger.json)、[restore_subset_plan.csv](../../artifacts/ecommerce-showcase/pitr_20261226_121006/model/restore_subset_plan.csv)、[restore_subset_ledger.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/model/restore_subset_ledger.json)。
- 错误批次与 INSERT 日志：[wrong_batch.sql](../../artifacts/ecommerce-showcase/pitr_20261226_121006/wrong_batch.sql)、[sql/baseline_inserts.jsonl](../../artifacts/ecommerce-showcase/pitr_20261226_121006/sql/baseline_inserts.jsonl)、[sql/wrong_inserts.jsonl](../../artifacts/ecommerce-showcase/pitr_20261226_121006/sql/wrong_inserts.jsonl)。
- 对账查询结果：[queries/baseline.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/queries/baseline.json)、[queries/wrong.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/queries/wrong.json)、[queries/restored.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/queries/restored.json)、[queries/original.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/queries/original.json)；探针 [queries/wrong_presence.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/queries/wrong_presence.json)、[queries/restored_absent.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/queries/restored_absent.json)、[queries/original_presence.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/queries/original_presence.json)；恢复节点全行原始输出 [sql/restored/27_select_all_rows.stdout](../../artifacts/ecommerce-showcase/pitr_20261226_121006/sql/restored/27_select_all_rows.stdout)。
- 快照：[snapshot/raftctl_snapshot.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/snapshot/raftctl_snapshot.json)、[snapshot/snapshot_MANIFEST.txt](../../artifacts/ecommerce-showcase/pitr_20261226_121006/snapshot/snapshot_MANIFEST.txt)、[snapshot/ARCHIVE_META.txt](../../artifacts/ecommerce-showcase/pitr_20261226_121006/snapshot/ARCHIVE_META.txt)、[snapshot/archive_meta_check.txt](../../artifacts/ecommerce-showcase/pitr_20261226_121006/snapshot/archive_meta_check.txt)。
- WAL 归档：[archive/archive_now.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/archive/archive_now.json)、[archive/wal_archive.manifest.txt](../../artifacts/ecommerce-showcase/pitr_20261226_121006/archive/wal_archive.manifest.txt)、[archive/wal_timeline.jsonl](../../artifacts/ecommerce-showcase/pitr_20261226_121006/archive/wal_timeline.jsonl)。
- PITR 输出与 HST1：[pitr/pitr_restore.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/pitr/pitr_restore.json)、[pitr/PITR_INFO.txt](../../artifacts/ecommerce-showcase/pitr_20261226_121006/pitr/PITR_INFO.txt)、[pitr/PITR_WAL_META.txt](../../artifacts/ecommerce-showcase/pitr_20261226_121006/pitr/PITR_WAL_META.txt)、[pitr/hst_prestart.json](../../artifacts/ecommerce-showcase/pitr_20261226_121006/pitr/hst_prestart.json)。
- 节点日志与指标：[nodes/restored_node.log](../../artifacts/ecommerce-showcase/pitr_20261226_121006/nodes/restored_node.log)、[nodes/node_0.log](../../artifacts/ecommerce-showcase/pitr_20261226_121006/nodes/node_0.log)、[metrics/restored_node.txt](../../artifacts/ecommerce-showcase/pitr_20261226_121006/metrics/restored_node.txt)、[metrics/baseline_node_1.txt](../../artifacts/ecommerce-showcase/pitr_20261226_121006/metrics/baseline_node_1.txt)、[metrics/wrong_node_1.txt](../../artifacts/ecommerce-showcase/pitr_20261226_121006/metrics/wrong_node_1.txt)。
- 独立重复运行：[pitr_20261226_121046/pitr_summary.json](../../artifacts/ecommerce-showcase/pitr_20261226_121046/pitr_summary.json)、[pitr_20261226_121046/pitr_report.md](../../artifacts/ecommerce-showcase/pitr_20261226_121046/pitr_report.md)。
- 完整 220 事件失败留档：[pitr_20261226_114411/pitr_summary.json](../../artifacts/ecommerce-showcase/pitr_20261226_114411/pitr_summary.json)、[pitr_20261226_114411/pitr_report.md](../../artifacts/ecommerce-showcase/pitr_20261226_114411/pitr_report.md)、[pitr_20261226_114411/archive/archive_now.stderr](../../artifacts/ecommerce-showcase/pitr_20261226_114411/archive/archive_now.stderr)、[pitr_20261226_114411/DIAGNOSTIC_NOTES.md](../../artifacts/ecommerce-showcase/pitr_20261226_114411/DIAGNOSTIC_NOTES.md)、[pitr_20261226_115057/pitr_summary.json](../../artifacts/ecommerce-showcase/pitr_20261226_115057/pitr_summary.json)。

## 9. 与既有验证流程的关系

- 本脚本没有发明新的恢复语义：快照/WAL 播种/`--archive-now`/`bustub-pitr restore --target-index`/恢复节点启动/`PITR_INFO` 与 HST1 校验均沿用 `scripts/demo/showcase_system.sh` 第 4 幕与 `scripts/linux/verify_pitr.sh` 的已验证实现与参数布局（`snapshots/snap-<N>/`、`wal/`、`PITR_INFO`、`PITR_WAL_META`、根目录与 `raft/` 两份 `hard_state.bin`）。
- 区别只在业务数据与对账规模：本幕在 `order_events` 上运行，使用真实 `bustub-sql-client` 逐条 INSERT/查询，增加了子集账本重算、按 kind/channel 双向对账、行集哈希比对、错误 ID 存在/缺席探针、原集群重启不滚动验证及完整清理审计；并如实记录了完整 220 行方案在本构建上的恢复容量边界。
