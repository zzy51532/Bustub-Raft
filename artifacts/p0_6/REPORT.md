# P0-6 完成报告：backup/PITR 严格 FENCE 后复验

> 依据：[`docs/整合/37_未完成项优先级与执行计划.md`](../../docs/整合/37_未完成项优先级与执行计划.md) §2 **P0-6
> backup/PITR 严格 FENCE 后复验**。
> 约束：不改 wire / disk 25 / 61 API，不触碰 `build/`；严格 FENCE 不弱化。
> 证据根：`artifacts/p0_6/`（本目录）。复跑脚本（同目录）：`run_p0_6_tests.sh` /
> `collect_evidence.sh` / `check_c4_hst1.sh`；真实 3 节点 e2e 见
> [`scripts/linux/verify_pitr.sh`](../../scripts/linux/verify_pitr.sh)。

**日期**：2026-11-29（Asia/Shanghai）。**环境**：WSL2 Ubuntu（Linux 6.18.40.1-microsoft-standard-WSL2，
x86_64），g++ 15.2.0，cmake 4.2.3，ninja 1.13.2，`build-linux` RelWithDebInfo。

## 0. 结论（TL;DR）

| 验收项 | 结果 | 证据 |
|---|---|---|
| 真实 3 节点：写数据 → 快照 → `file://` 对象存储归档 → 备份恢复 → PITR `--target-index`/`--target-time` → 重启 Query → 行数/checksum/term 不回退 | **PASS**（63 项断言 ×2 轮，0 失败） | [`verify_pitr_1.log`](logs/verify_pitr_1.log)、[`verify_pitr_2.log`](logs/verify_pitr_2.log) |
| `verify_backup.sh` ×10 | **10/10 PASS**（合计 20720 ms） | [`logs/summary.txt`](logs/summary.txt) + `logs/verify_backup_01..10.log` |
| `pitr_test.py` | **15/15 PASS** | [`pitr_test.log`](logs/pitr_test.log) |
| `pitr_cli_e2e.py`（`file://` 对象存储归档 PITR） | **7/7 PASS** | [`pitr_cli_e2e.log`](logs/pitr_cli_e2e.log) |
| `recovery_e2e_test` | **5 passed / 1 skipped（按设计）/ 0 failed** | [`recovery_e2e.log`](logs/recovery_e2e.log) |
| C4 严格 FENCE 后备份脚本生成**合法 HST1** | **PASS**（逐字节 + 运行期 + 两类负例） | [`c4_hst1.log`](logs/c4_hst1.log) |
| 61 API / disk 25 / wire 不变、`build/` 未动 | **PASS**（静态门禁 6/6；`build/` 0 文件变化） | [`verify_dir1_static.log`](logs/verify_dir1_static.log) |

**产品侧失败：0。** P0-6 期间只改了两个**脚本**（详见 §8），并在开发过程中修复了若干
e2e 脚本自身的缺陷（§6，均是验证脚本 bug，不是产品 bug）；FENCE 没有被弱化，反而新增了
"启动前 HST1"留档与逐字节断言、以及"缺 HST1 / term 回退必须 FENCE"负例。

## 1. 构建（WSL 串行，不与其它 ninja 并发）

命令（WSL，仓库根目录；全程仅本任务在跑构建，测试阶段无编译）：

```bash
cd /mnt/c/Users/Administrator/Desktop/bustub-master
cmake --build build-linux -j16        # 已预先 cmake 配置：RelWithDebInfo + Ninja
```

结果（[`logs/build.log`](logs/build.log)）：

- `[20/20]`，`Elapsed (wall clock): 0:26.43`，exit 0，Maximum RSS 239292 KB；
- 本次只重编/重链 20 个 target（树已基本构建过：`bustub-replica`/`bustub-pitr`/`raftctl`/
  `bustub-sql-client`/`replicationd`/`recovery_e2e_test` 等）；未出现并发编译。
- 关键二进制 sha256（本次复验所用）：
  - `build-linux/bin/bustub-replica` `642ef8cf092b922886712169f5690adffeb9e4f9f62a52a256ad2b837f193932`
  - `build-linux/bin/bustub-pitr` `dd6818cd5597b5e03f6c78742dfb199deeaf823ca369931da8e8bac0111afb77`
  - `build-linux/bin/raftctl` `26517cffd9c735d66fc9a2d75c9d67bcd5f0b4935a9c77af0b43d48431c3f33a`
  - `build-linux/bin/replicationd` `d0396fd1543d56edcc979d6085c91b19e0c81be125fc9782692e0f14e39f395e`
  - `build-linux/bin/bustub-sql-client` `41a586ab7caf49d8840bf18ba8134562e6f16a3368394f40c25182fd329a5fa9`
  - `build-linux/test/recovery_e2e_test` `3e5ec91b44e66c927153cd0125f1ec2bf15a3054c6ac08ac5ab11113d826a01f`
- `build/`（Windows/MSVC 目录）：`find build -newermt "2026-11-29 22:28"` = **0 文件**，未触碰。

## 2. 任务 1：真实 3 节点 → 快照 → file:// 对象存储归档 → 备份恢复/PITR → 重启 Query

新增脚本：[`scripts/linux/verify_pitr.sh`](../../scripts/linux/verify_pitr.sh)（对应
`docs/整合/25` §9.2 计划中未交付的 `verify_pitr.sh`）。复跑：

```bash
bash scripts/linux/verify_pitr.sh            # 工作目录 artifacts/p0_6/verify_pitr
```

两轮结果均 **PASS**（每轮 63 PASS / 0 FAIL；wall 13s / 11s，见
[`verify_pitr_1.log`](logs/verify_pitr_1.log)、[`verify_pitr_2.log`](logs/verify_pitr_2.log)）：

1. **3 节点真实集群**：3 个 `bustub-replica --serve`（Raft + BusTub SQL，
   `--object-store-uri file://<work>/objectstore --archive-prefix p06 --archive-dir <node>/wal-archive`），
   `/readyz` 3/3 = 200、选出 leader（两轮 leader 分别为 node1 / node0，随机空闲端口）。
2. **写数据**：`CREATE TABLE pitr(v int)` + `INSERT 0..9`（每条 SQL = 1 条 Raft 记录）。
3. **快照**：`raftctl --snapshot` → `snapshot index=12 bytes=139539`，
   leader 本地 `snap/snap-12/{MANIFEST,state.bin}`；`last_index=12 last_term=2`。
4. **快照后再写 5 行**（10..14），集群状态 `COUNT(*)=15`、`SUM(v)=105`。
5. **file:// 对象存储归档**：
   - 运行期 `ArchiveCoordinator`（默认 5s 周期）自动上传快照世代：
     `p06/snapshots/snap-12/{MANIFEST,state.bin,ARCHIVE_META}`（脚本轮询到齐后校验
     MANIFEST ⇄ ARCHIVE_META ⇄ state.bin 的 index/term/bytes/CRC 交叉一致；
     本次运行 `state_bytes=139539 state_crc=85805ed8`，快照含时间相关 request_id，
     **跨运行 state_crc 不要求相同，只要求内部自洽**）；
   - 停机后按 `WalLog::TruncateBefore` 的 **GC 语义**把 leader 的真实 WAL 段 +
     `wal_timeline.jsonl` 放入 `archive-dir`，再跑生产归档路径
     `bustub-replica --archive-now`（`ArchiveCoordinator::RunOnce` 同源）→
     `p06/wal/wal-000000001.log` + `wal_archive.manifest` + `wal_timeline.jsonl`：
     ```text
     first_index=1 last_index=17 records=17 total_bytes=1554
     segment sha256=dc86b39004be5f28223ebad7d5f397f0cfb2e2c1f886ca35cd41be72e350c887
     timeline records=17 first_index=1 last_index=17 sha256=ba05acc2...0992afa
     ```
6. **WAL 语义核对（脚本从真实 WAL 解析）**：index 1 = 选举 no-op（term 2），
   index 2 = `CREATE TABLE`，index 3..12 = `INSERT 0..9`（=快照内），
   index 13..17 = 快照后的 `INSERT 10..14`；`TARGET_INDEX` 取 `INSERT 12` 的记录
   = **index 15**（快照之后第 3 条），故期望可见行集合 = `0..12`。
7. **备份恢复（`--snapshot-index 12`）→ 启动 `bustub-replica`（SQL）→ Query**：
   - `PITR_INFO`: `restore_mode=snapshot_only snapshot_index=12 snapshot_term=2
     target_index=12 records_replayed=0 hard_state_term=2 voted_for=-1`；
   - `/readyz` 200、无 FENCE；Query `COUNT(*)`=**10**、`SUM(v)`=**45**、
     行集合=**`0,1,...,9`**；`raft_term` 2→**3**（≥ 归档 term 下界 2）；
   - 杀进程后**崩溃重启**再 Query：行数/行集合不变；`raft_term` 3→**4**（term 不回退）。
8. **PITR `--target-index 15` → 启动 → Query**：
   - `PITR_INFO`: `target_index=last_wal_index=15 records_replayed=3`（= 15-12，
     即只重放 index 13..15，index 16/17 被精确裁掉）；
   - Query `COUNT(*)`=**13**、`SUM(v)`=**78**、行集合=**`0..12`**（13/14 不可见，行集合精确）；
   - `/readyz` 200、无 FENCE；`raft_term` 2→3；崩溃重启后 Query 一致、`raft_term` 3→4。
9. **PITR `--target-time 1795964669257`（= index 15 的 timeline `ts_ms`）→ 启动 → Query**：
   - 工具经归档 timeline 解析为 `index=15`（`PITR_INFO resolved_target_time_ms` 与
     `target_index=15` 双校验）；Query 同样 `13`/`78`/`0..12`；
   - `/readyz` 200、无 FENCE；`raft_term` 2→3→4（重启后不回退）。
10. **C4 FENCE 负例（证明 FENCE 未被弱化）**：
    - 删掉恢复目录里的 HST1（term=0 < 日志 term 2）→ 启动**被拒绝**（rc=2，
      日志含 `term_fence`；`/readyz` 从未 200）；
    - HST1 改成 `term=1`（CRC 仍合法，仍 < 2）→ 启动**被拒绝**（rc=2，`term_fence`）。

恢复产物布局与 HST1（本次运行）：

```text
restore_index/
  snap/snap-12/{MANIFEST,state.bin}          # SnapshotStore 只认 snap-<N>/（未摊平）
  raft/{CURRENT(base_index=12),wal-000000013.log,wal_timeline.jsonl}
  hard_state.bin  (= HST1：term=max(snapshot_term, WAL max term)=2, voted_for=-1, CRC 合法)
  hard_state.restore.bin                     # P0-6 留档：启动前的 HST1（节点选举后会覆写 hard_state.bin）
  PITR_INFO / PITR_WAL_META
```

## 3. 任务 2：四组回归/专项测试

复跑入口：[`run_p0_6_tests.sh`](run_p0_6_tests.sh)（不构建，只跑测试；结果
[`logs/summary.txt`](logs/summary.txt)）。

| # | 测试 | 结果 | 数字 | 日志 |
|---|---|---|---|---|
| 1 | `bash scripts/linux/verify_backup.sh` ×10 | **10/10 PASS** | 总 20720 ms（单轮 1811–2186 ms） | [`verify_backup_01..10.log`](logs/verify_backup_01.log) |
| 2 | `python3 scripts/linux/pitr_test.py --build-dir build-linux` | **15/15 PASS** | 15 用例逐条 PASS；含 `hard-state-prevents-term-rollback` | [`pitr_test.log`](logs/pitr_test.log) |
| 3 | `python3 scripts/linux/pitr_cli_e2e.py --build-dir build-linux` | **7/7 PASS** | 真实 3 节点产物 → `file://` store → `--target-index`/`--target-time`/`--snapshot-index` + 负例 | [`pitr_cli_e2e.log`](logs/pitr_cli_e2e.log) |
| 4 | `BUSTUB_PITR_BIN=build-linux/bin/bustub-pitr build-linux/test/recovery_e2e_test` | **5 passed / 1 skipped / 0 failed** | 1901 ms；SKIP 是 `harness-only 子进程工作负载`（按设计，P0-5 同口径） | [`recovery_e2e.log`](logs/recovery_e2e.log) |

- `verify_backup.sh` 每轮都覆盖"3 节点写 10 条 → 在线快照（index=11/term=2）→ 备份 →
  备份后覆盖写 → 恢复单节点 → Query k0=v0 → 备份后的写不可见"，且每轮都输出新增的
  `[restore] C4 HST1 ok: ... term=2 (==MANIFEST.last_term) voted_for=-1 crc32=cd41b776`。
- `recovery_e2e.log` 里出现一行 `error ... event=recovery_fence reason=term_fence: hard state
  term 1 < log term 2` 是**负例用例的预期输出**（该用例专门验证 C4 FENCE），不是失败。
- 独立静态门禁（不构建）：`bash scripts/linux/verify_dir1.sh --static-only` →
  `PASS=6 FAIL=0`，其中 S3b disk 25 sha256、S4c 61 API 逐字、S5 wire 常量、S6 `/readyz`、
  S7 CI 接线均 PASS（[`verify_dir1_static.log`](logs/verify_dir1_static.log)）。

## 4. 任务 3：C4 严格 FENCE 后"备份脚本生成的 HST1"是否合法

检查脚本：[`check_c4_hst1.sh`](check_c4_hst1.sh)；结果为 **PASS**
（[`c4_hst1.log`](logs/c4_hst1.log)），复跑：

```bash
bash artifacts/p0_6/check_c4_hst1.sh
```

| 检查 | 结果 |
|---|---|
| `verify_backup.sh` 在**启动恢复节点之前**留档的 HST1：`artifacts/backup-verify/restore/hard_state.pre_start.bin`（sha256 `a86918d5...7de287e7`） | **合法**：20B / magic `HST1` / version 1 / `term=2 == MANIFEST.last_term=2` / `voted_for=-1` / CRC32(前16B)=`cd41b776` |
| 用这份 HST1 真实启动 `replicationd`（kv）恢复节点 | `/readyz` 200、选主、`--query k0` → `found=1 value=v0`；日志无 FENCE |
| 负例 A：删除 HST1（term=0） | **FENCE 拒绝启动**（rc=1，日志 `term_fence`） |
| 负例 B：HST1 `term=1`（CRC 合法，< snapshot_term=2） | **FENCE 拒绝启动**（rc=1，日志 `term_fence`） |
| PITR 侧（`bustub-pitr` 恢复**时刻**的 HST1 留档 `restore_index/hard_state.restore.bin`） | **合法**：term=2、voted_for=-1、CRC 合法，且 `== PITR_INFO.hard_state_term`、`>= snapshot_term` |

说明：恢复节点启动后会在首次选举把 HST1 term 加 1（`hard_state.bin` 变为启动后状态），
所以"合法性"必须在**启动前**留档检查——`verify_backup.sh` 与 `verify_pitr.sh` 都按此
留档（`hard_state.pre_start.bin` / `hard_state.restore.bin`）。`verify_backup.sh` 的改动
**只增加留档 + 断言**，不改变恢复语义，更不弱化 FENCE（见 §8 的 diff）。

## 5. 关键命令汇总

```bash
# 0) WSL 串行构建（不并发）
cd /mnt/c/Users/Administrator/Desktop/bustub-master
cmake --build build-linux -j16

# 1) 真实 3 节点 → 快照 → file:// 对象存储归档 → 备份恢复/PITR index+time → 重启 Query
bash scripts/linux/verify_pitr.sh

# 2) 回归/专项
bash artifacts/p0_6/run_p0_6_tests.sh       # backup×10 + PITR 15 + PITR CLI 7 + recovery_e2e

# 3) C4 严格 FENCE 后 HST1 合法性（正例 + 缺 HST/term 回退负例）
bash artifacts/p0_6/check_c4_hst1.sh

# 4) 静态门禁（61 API / disk 25 / wire）
bash scripts/linux/verify_dir1.sh --static-only

# 5) 一次性收集上面 1)+3)+4) 的证据到 logs/
bash artifacts/p0_6/collect_evidence.sh
```

## 6. 失败与修复记录（均为验证脚本自身缺陷；产品失败 0）

| # | 现象 | 根因 | 修复（只改脚本） |
|---|---|---|---|
| 1 | 首次探针 3 节点只有 node0 起来 | `bustub-replica --peers` 要**端口列表**（`p0,p1,p2`），不是 replicationd 的 `id:host:port` | 探针/新脚本改用端口列表 |
| 2 | `verify_pitr.sh` 首版对恢复节点 Query 全部 `ERROR: no leader / timeout` | `sql_*` 函数沿用**集群端口**，恢复节点是另一个端口 | 引入 `SQL_PORTS`，恢复节点查询切到自身端口 |
| 3 | WAL 解析报 `bad record magic` | 记录 magic 常量写错（`0x31524C57` → `0x524C4157` / `WALR`） | 修正常量 |
| 4 | `verify_pitr.sh` 语法错误 `unexpected end of file from '{'` | bash heredoc 与 `python3 ... <<'PY' \|\| { ... }` 组合解析问题 | 改成 `\|\| VAR=0` + 后续 `if` |
| 5 | `check_c4_hst1.sh` 误判 PITR HST1 `term=4 != 2` | 恢复节点启动后选举把 HST1 覆写（PITR_INFO 记录的是恢复时刻） | `verify_pitr.sh` 增加 `hard_state.restore.bin` 启动前留档；检查读留档 |
| 6 | `verify_backup.sh` 运行后只剩"启动后"HST（term=3） | 同上 | 追加"启动前 HST1"留档 + 逐字节断言（**仅强化**） |
| 7 | 证据第 2 轮曾出现选举抖动（snapshot_index=13/term=4，脚本仍 PASS） | 启动初期 leader 抖动，多了一条 no-op | 写入前等 leader 的 `raft_commit_index>=1`；之后两轮稳定 12/2 |

> 没有为了"变绿"去改产品代码或放宽断言：e2e 失败全部是脚本自身 bug；FENCE 相关负例
> 反而新增，且通过（缺 HST1 / term 回退都被拒绝启动）。

## 7. 边界与未覆盖（如实登记）

1. **WAL 归档口径**：`wal_archive` 的严格口径是"**活动段永不归档**"，`WalLog::TruncateBefore`
   只在段被 GC 回收时才把段复制进 `archive_dir`。本 e2e 只有 1 个 64 MiB 级活动段（远未到
   轮转阈值），所以运行期只有快照世代进了对象存储；停机后脚本按 **GC 语义**把 leader 的真实
   WAL 段 + timeline 放进 `archive-dir`，再由生产归档路径 `--archive-now` 上传。对象存储里的
   snapshot / WAL / timeline 都是真实产物（无 mock），但"WAL 归档点"是**停机封存**而不是
   运行期每段；生产上的 WAL 归档 RPO = 最后一个已封存段（滞后一个活动段），本次没有制造
   64 MiB 写量去触发运行期轮转。P0-6 的验收（备份 10/10、PITR 15/15、term 不回退）不依赖这一点。
2. **状态机元数据**：`bustub-pitr --state-machine` 只接受 `kv|log`，且只写入 `PITR_INFO`
   元数据（不影响恢复字节）。恢复 SQL 数据时脚本不传该参数，故 `PITR_INFO` 里
   `state_machine=kv` 只是元数据；**恢复节点必须用 `bustub-replica`（SQL）启动**，
   `replicationd` 只有 kv/log 状态机，不能加载 SQL 快照。
3. **PITR 精度前提**：本 e2e 的每条 SQL = 1 条 Raft 记录，目标 index 落在 SQL 命令边界；
   若 target 落在多记录事务（`BEGIN/.../COMMIT`）中间，`--target-index` 的语义/期望未在本
   次覆盖。
4. **`--target-time` 分辨率**：timeline `ts_ms` 为毫秒；脚本两次写之间 sleep 30 ms 保证不同
   毫秒。若两条记录落在同一毫秒，`LookupRecordAtOrBefore` 会解析到后一条，脚本的
   `resolved_target_time == 目标 index` 断言会 **FAIL 而不是静默错**。
5. **对象存储后端**：只用 `file://` 本地 adapter（S3/MinIO 属 P1-2 范围，本 build 显式
   unsupported，退出 2）。
6. **CI 接线**：`verify_pitr.sh` 目前**未接入 `ci.sh`**（P0-6 验收未要求；doc25 曾规划 full
   阶段）。静态门禁里的 "S7 CI 接线" 只检查既有 P0-5/P6/PITR CLI 项，本次 PASS 不受影响。
7. **夹具覆盖**：`artifacts/backup-verify` 每次 `verify_backup.sh` 都会重建（最后 10/10 的
   产物即当前夹具）；`pitr_test.py` / `pitr_cli_e2e.py` 以它为真实夹具（snapshot 11/term 2，
   WAL 1..12）。
8. **recovery_e2e 的 1 skipped** 是 `harness-only 子进程工作负载`（由 CrashHarness 通过
   环境变量启动）按设计 SKIP，与 P0-5 报告同口径。
9. **构建**：`build-linux` 为预先配置好的 RelWithDebInfo 构建；本次"WSL 串行构建"只重链/重编
   20 个 target（26.43 s）。`build/`（MSVC）未改动。未做 sanitizer 构建（不在 P0-6 范围）。

## 8. 变更清单与备份

**改动（仅脚本；`src/`、`test/`、`tools/` 0 文件变化；`build/` 0 文件变化）**

| 文件 | 类型 | sha256（改后） | 说明 |
|---|---|---|---|
| [`scripts/linux/verify_backup.sh`](../../scripts/linux/verify_backup.sh) | 修改（+~50 行，**仅追加断言/留档**） | `9c5bbddafbbea7b7e5b7a31ded1e607e8520a06fdcfc8ec6f51bce8e4508d01a` | 追加"启动前 HST1 留档 + magic/version/term/voted_for/CRC32 断言"（原 sha256 `f0d3d7ce...698e52f2`） |
| [`scripts/linux/verify_pitr.sh`](../../scripts/linux/verify_pitr.sh) | 新增 | `0cd0f086cd914040e63aed320e8f8201d856d35dc77a4c95d027b929aee9310b` | 真实 3 节点 → file:// 对象存储归档 → 备份恢复/PITR index+time → 重启 Query + C4 FENCE 负例 |
| `artifacts/p0_6/*.sh` | 新增 | — | `run_p0_6_tests.sh` / `collect_evidence.sh` / `check_c4_hst1.sh` 证据运行器 |

**未改动（与备份 sha256 逐字一致）**：`pitr_test.py`（`67e7873a...0cd25751`）、
`pitr_cli_e2e.py`（`fcea2c65...a2092a5e6`）、`pitr_restore.sh`（`3669f5c2...df18d2`）、
`pitr_truncate_wal.py`（`8d211921...babbf`）。

**改动前备份**（按任务要求，在动手前先备份到 `%TEMP%`）：

```text
C:\Users\Administrator\AppData\Local\Temp\p0_6_backup\
  verify_backup.sh                     # 改动前原版（sha256 f0d3d7ce...698e52f2）
  verify_backup.sh.after_c4_audit      # 改动后版本
  verify_backup.sh.diff                # 改动 diff（仅追加）
  verify_pitr.sh.new_p0_6              # 新增脚本副本
  pitr_test.py / pitr_cli_e2e.py / pitr_restore.sh / pitr_truncate_wal.py   # 未改动原件
  README.md / SHA256SUMS
```

diff 同时留档在 [`verify_backup.sh.diff`](verify_backup.sh.diff)。

## 9. 证据索引

| 证据 | 路径 |
|---|---|
| 构建日志（20 targets / 26.43 s） | [`logs/build.log`](logs/build.log) |
| backup 10/10 每轮日志 | [`logs/verify_backup_01.log`](logs/verify_backup_01.log) … [`logs/verify_backup_10.log`](logs/verify_backup_10.log) |
| 测试结果汇总 | [`logs/summary.txt`](logs/summary.txt) |
| PITR 15/15 | [`logs/pitr_test.log`](logs/pitr_test.log) |
| PITR CLI file:// 归档 7/7 | [`logs/pitr_cli_e2e.log`](logs/pitr_cli_e2e.log) |
| recovery_e2e（5 passed/1 skipped） | [`logs/recovery_e2e.log`](logs/recovery_e2e.log) |
| 真实 3 节点 PITR e2e ×2 | [`logs/verify_pitr_1.log`](logs/verify_pitr_1.log)、[`logs/verify_pitr_2.log`](logs/verify_pitr_2.log) |
| file:// 对象存储现场（快照+WAL+timeline） | [`verify_pitr/objectstore/p06/`](verify_pitr/objectstore/p06) |
| 三种恢复产物 + PITR_INFO + HST1 | [`verify_pitr/restore_snapshot/`](verify_pitr/restore_snapshot)、[`restore_index/`](verify_pitr/restore_index)、[`restore_time/`](verify_pitr/restore_time) |
| C4 HST1 正例/负例 | [`logs/c4_hst1.log`](logs/c4_hst1.log) |
| 静态门禁（61 API/disk 25/wire） | [`logs/verify_dir1_static.log`](logs/verify_dir1_static.log) |
| verify_backup 改动 diff | [`verify_backup.sh.diff`](verify_backup.sh.diff) |
