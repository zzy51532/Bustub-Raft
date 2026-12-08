# 方向一 C0 只读基线 MANIFEST — `dir1_c0_20261128`

> **文档性质**：回滚基线说明（证据 + 恢复手册），不是设计方案。
> **用途**：方向一「正确性硬化」的 **C0 前置只读快照**，作为 C1–C8 全部改动的 before 回滚点。
> **上游依据**：[`docs/整合/32_系统SLO与一致性契约.md`](../../../docs/整合/32_系统SLO与一致性契约.md)、
> [`33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md)、
> [`34_崩溃矩阵与恢复语义.md`](../../../docs/整合/34_崩溃矩阵与恢复语义.md)。
> **一句话**：本目录是 **2026-11-28 23:49–23:50（Asia/Shanghai）工作区** 66 个关键源码文件的
> 逐字节只读快照，**校验 66/66 OK、工作区对账 66/66 SAME、恢复 dry-run 66/66 SAME**。
> **边界**：C0 只做基线，**不改任何源码 / CMake / build**；快照过程未写 `build*/`、`third_party/`。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `dir1_c0_20261128` |
| 对应阶段 | 方向一 **C0（契约 + 只读基线）**，见 [`33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md) §6-C0 |
| 创建时间 | capture `2026-11-28 23:49:51 +0800` → `23:49:53 +0800`；seal/verify 见 `_meta/keyfacts.tsv`、`_meta/verify.log` |
| 创建者 | Agent `dir1-c0-contract`（写范围：`docs/整合/32–34` 与 `artifacts/rollback/dir1_c0_20261128/**`） |
| 仓库根 | Windows `C:\Users\Administrator\Desktop\bustub-master`；MSYS `/c/Users/Administrator/Desktop/bustub-master` |
| 基线目录 | `artifacts/rollback/dir1_c0_20261128/` |
| 覆盖范围 | **66 个关键源码文件**（12 个目录：`src/include/replication`、`src/replication`、`src/include/bustub_replica`、`src/bustub_replica`、`test/recovery`、`test/replica`、`tools/replicationd`、`tools/bustub-replica`、`tools/bustub-sql-client`、`tools/bustub-pitr`、`scripts/linux`、`docs/整合`） |
| 文件数 / 字节数 | **66 / 950495**（约 0.91 MiB） |
| 校验结果 | 自校验 **OK:66 / FAILED:0**；工作区对账 **SAME:66 / DIFF:0**；恢复 dry-run **SAME:66 / DIFF:0**，目录级 `diff -r` **5/5 rc=0** |
| 树摘要 | `tree_digest = 6ef9cb4a50ecac0875e0a8b0a02f73bb6c191bebf7774d0b52259e7dedf659b8`（见 `TREE.sha256`） |
| 状态 | ✅ **可作为方向一 C1–C8 的 before 回滚点**；R3_after（Phase 4 终态）对方向一已过期（§1.4） |

### 1.1 目录内容（哪些用于恢复，哪些只是证据）

| 路径 | 性质 | 说明 |
|---|---|---|
| `files/` | **恢复用** | 66 个源文件，镜像仓库相对路径（如 `files/src/replication/raft_node.cpp`）；恢复时只复制本目录 |
| `MANIFEST.md` | 证据 | 本文：基线信息、文件清单、校验结果、与既有基线关系、恢复命令、局限 |
| `SHA256SUMS` | 机器校验 | 66 行 GNU `sha256sum` 格式（路径前缀 `files/`），Linux 可直接 `sha256sum -c` |
| `FILELIST.tsv` | 证据 | 66 行：`path / bytes / mtime / sha256`（LF 行尾，UTF-8） |
| `TREE.sha256` | 机器校验 | `files/` 全量 checksum 清单的 sha256（checksum-of-checksums） |
| `MAC.txt` | 机器校验 | **完整性链**：对 `SHA256SUMS`/`FILELIST.tsv`/`TREE.sha256`/`MANIFEST.md`/`DRYRUN.log` 逐个记录 sha256（§4） |
| `DRYRUN.log` | 证据 | 恢复 dry-run 的命令、判据与实测输出 |
| `_meta/` | 证据 | 生成器 `baseline.py`、capture/verify 日志、逐文件对账、guard 树指纹、关键事实表（**不参与恢复**） |

### 1.2 覆盖清单（按目录）

| # | 目录 | 文件数 | 字节数 | 覆盖内容 |
|---|---|---|---|---|
| 1 | `src/include/replication/` | 18 | 94214 | `raft_node.h` / `wal_writer.h` / `snapshot_service.h` / `snapshot_store.h` + WAL 落盘格式头（`wal_record` / `wal_log` / `wal_storage` / `wal_entry` / `wal_file`）/ `hard_state` / `snapshot_file` / `state_machine_host` / `log_store` / `raft_state` / `fault_injection` / `http_server`（就绪端点） |
| 2 | `src/replication/` | 12 | 171441 | 上述头文件的实现（`raft_node.cpp` 1685 行、`wal_writer.cpp`、`snapshot_service.cpp`、`snapshot_store.cpp`、`wal_log.cpp`、`wal_file.cpp`、`wal_record.cpp`、`hard_state.cpp`、`snapshot_file.cpp`、`state_machine_host.cpp`、`fault_injection.cpp`、`http_server.cpp`） |
| 3 | `src/include/bustub_replica/` | 5 | 56717 | `replica_app.h`（生命周期状态机）/ `replica_builder.h` / `archive_coordinator.h` / `replica_archive_service.h` / `sql_replica_service.h`（读策略） |
| 4 | `src/bustub_replica/` | 5 | 116181 | 对应实现；含 `replica_app.cpp`（Start/Stop 顺序）、`sql_replica_service.cpp`（三种读策略） |
| 5 | `test/recovery/` | 11 | 154490 | 崩溃/耐久/故障注入/快照安装/一致性测试宿主：`crash_matrix` / `durability` / `fault_injection` / `dst`(+`dst_sim.h`) / `wal_log` / `wal_file` / `snapshot_state` / `chunked_snapshot` / `multi_node` / `linearizability` |
| 6 | `test/replica/` | 3 | 87811 | `raft_p0_regression_test`（P0 回归）/ `replica_app_test`（生命周期）/ `replica_embedded_test`（重启恢复） |
| 7 | `tools/replicationd/` | 1 | 30100 | 进程入口：周期快照线程、`/metrics` `/healthz` `/readyz` 装配、停机顺序（RTO/就绪口径来源） |
| 8 | `tools/bustub-replica/` | 1 | 10293 | CLI 配置面（`--object-store-uri` / `--archive-prefix` / lease flags 等） |
| 9 | `tools/bustub-sql-client/` | 1 | 10619 | 客户端读协议：`--stale-read`、两阶段 follower 读（先取 read_index 再 follower 读） |
| 10 | `tools/bustub-pitr/` | 1 | 51965 | PITR 恢复内核（`--target-index` 语义、`hard_state` term 不回退） |
| 11 | `scripts/linux/` | 4 | 41506 | `ci.sh`（54 target / 16 阶段 / 覆盖率门禁）、`verify_phase6.sh`（静态不变量门禁）、`verify_p4.sh`、`verify_p5.sh`（kill -9 / soak 实测口径） |
| 12 | `docs/整合/` | 4 | 125158 | doc28–31（方向一的现状口径来源：Phase 6 完成报告、P3 S3、P4b legacy 退场、P4c 覆盖率） |
| — | **合计** | **66** | **950495** | 与 `FILELIST.tsv` / `_meta/dir_counts.tsv` 实测一致 |

### 1.3 为什么是这 66 个文件（选择理由）

1. **任务指定阅读面 10 个**：`raft_node.h/.cpp`、`wal_writer.*`、`snapshot_service.*`、`snapshot_store.*`、`replica_app.*`——方向一所有不变量/崩溃点的代码锚点都在这里。
2. **解码崩溃现场所需**：崩溃矩阵要判断"磁盘上留下了什么"，必须能独立读懂 WAL 记录/段头（`WALR`/`WLS1`）、`hard_state`（`HST1`）、快照 `MANIFEST`/`state.bin` 的字节级格式，因此带上 `wal_record.*`、`wal_log.*`、`wal_storage.h`、`wal_file.*`、`hard_state.*`、`snapshot_file.*`。
3. **恢复路径与生命周期**：`replica_app.*`/`replica_builder.*` 决定"重启时谁先启动、谁先 fsync"，`archive_coordinator.*`/`replica_archive_service.*` 决定"RPO 的远端副本口径"。
4. **读一致性面**：`client_messages.h`（`SqlReadPolicy` 三档）、`sql_replica_service.*`（三种读路径实现）、`tools/bustub-sql-client/main.cpp`（客户端两阶段 follower 读协议）。
5. **运维入口与就绪语义**：`tools/replicationd/replicationd.cpp`（周期快照线程 + `/readyz` = leader 存在）、`src/include/replication/http_server.h` / `src/replication/http_server.cpp`（端点契约）。
6. **PITR/RTO 口径**：`tools/bustub-pitr/pitr_restore.cpp`（`--target-index`、`hard_state` 修复）。
7. **会被 C1–C8 修改的测试宿主**：方向一新增用例优先写入既有 `test/recovery/*` 与 `test/replica/raft_p0_regression_test.cpp`，基线必须包含它们的 before 版本。
8. **门禁与验收口径**：`ci.sh` 的 54 target / 16 阶段 / `COV_LINE_GATE=83.7`、`verify_phase6.sh` 的 A2/A3/C1 断言是 C1–C8 的回归门禁；`verify_p4.sh`/`verify_p5.sh` 是 RTO/RPO 的实测来源。

### 1.4 与既有回滚基线的关系（避免误用旧基线）

| 既有基线 | 与本基线的关系 | 结论 |
|---|---|---|
| `artifacts/rollback/R0_20261127`（11 文件，Phase 4 前） | 仅少量同名 | **已过期**，不得用于方向一 |
| `artifacts/rollback/R0b_20261127`（226 文件，Phase 4 S4/S5 前） | 部分同名，Phase 5/6/7 大量变更 | **已过期** |
| `artifacts/rollback/R3_after_20261127`（Phase 4 终态） | 逐文件对账：**31 个逐字节相同 / 18 个已变 / 17 个不存在**（见 §1.5） | Phase 4 基线，**不能**代表方向一 before |
| `artifacts/rollback/p5_s1_20261127`、`p5_t09_20261127` | Phase 5 局部（before/after 成对） | 历史证据，仅供差分 |
| `artifacts/rollback/p6_*` | **不存在**（Phase 6 报告 §13 已诚实登记 R-P6-11） | 无可用的 Phase 6 回滚点 |

### 1.5 相对 R3_after 的漂移（为什么必须新建基线）

逐文件 sha256 对账（`python3`，与 `artifacts/rollback/R3_after_20261127/files/` 比）：

```text
same=31  diff=18  absent=17   （共 66）
```

- **18 个已变**：`scripts/linux/ci.sh`；`src/include/replication/raft_node.h`、`snapshot_service.h`、
  `wal_log.h`、`wal_storage.h`、`wal_writer.h`；`src/replication/raft_node.cpp`、`snapshot_service.cpp`、
  `wal_writer.cpp`；`tools/replicationd/replicationd.cpp`；以及 8 个测试文件（`chunked_snapshot` /
  `durability` / `fault_injection` / `multi_node` / `snapshot_state` / `wal_file` / `wal_log` /
  `raft_p0_regression`）。原因：Phase 4 S4–S6（RaftNode 拆分、R-SNAP 收口）、Phase 5（Builder/App）、
  Phase 7 P2a/P4a/P4b/P4c。
- **17 个不存在**：`src/bustub_replica/*`（Phase 5 Builder/App/归档服务）、`src/include/bustub_replica/*`、
  `src/bustub_replica/archive_coordinator.*`、`test/replica/replica_app_test.cpp`、`replica_embedded_test.cpp`、
  `tools/bustub-pitr/pitr_restore.cpp`、`tools/bustub-replica/options.cpp`、`scripts/linux/verify_phase6.sh`、
  `docs/整合/28–31`。
- **31 个相同**：落盘格式实现（`wal_record.*`、`wal_file.*`、`hard_state.*`、`snapshot_file.*`）、
  `snapshot_store.*`、`sql_state_machine` 系、`dst_test`/`linearizability_test` 等，
  印证"disk 25 文件冻结"的历史口径与部分测试未随 Phase 5–7 变化。

---

## 2. 校验（验收命令与实测结果）

### 2.1 基线完整性（副本内部逐文件）

```bash
cd artifacts/rollback/dir1_c0_20261128
sha256sum -c SHA256SUMS          # Linux/GNU coreutils；本机 Windows 用下一行
python3 _meta/baseline.py verify # 本机口径：SHA256SUMS + 工作区对账 + dry-run + MAC 链
```

实测（`_meta/stepA.log`、`_meta/verify.log`）：

```text
sha256_self_check = OK:66 FAILED:0
```

### 2.2 工作区对账（基线副本 vs 当前工作区，逐文件 sha256）

```text
workspace_compare = SAME:66 DIFF:0
```

明细：`_meta/workspace_compare.log`。语义：这 66 个文件在 capture 时刻与工作区**逐字节相同**，
因此本基线可作为"改动前"的可信对照。

### 2.3 恢复 dry-run（files/ → 临时目录 → 与工作区逐字节比较）

```text
restore_dryrun   = SAME:66 DIFF:0
dryrun_tree_diff = clean (0 differences)  # docs/scripts/src/test/tools 五个顶层 diff -r rc=0
```

明细与命令：`DRYRUN.log`、`_meta/dryrun_diff.log`、`_meta/dryrun_tree_diff.log`。

### 2.4 MAC 完整性链（§4）

```bash
python3 _meta/baseline.py verify   # [4] MAC 链校验：BAD=0
```

---

## 3. 结构与恢复方法

### 3.1 目录树

```text
artifacts/rollback/dir1_c0_20261128/
├── files/                     # 66 个关键源码（镜像仓库相对路径）★恢复用
│   ├── src/include/replication/*.h
│   ├── src/replication/*.cpp
│   ├── src/include/bustub_replica/*.h
│   ├── src/bustub_replica/*.cpp
│   ├── test/recovery/*.cpp|*.h
│   ├── test/replica/*.cpp
│   ├── tools/replicationd/*.cpp
│   ├── tools/bustub-replica/*.cpp
│   ├── tools/bustub-sql-client/*.cpp
│   ├── tools/bustub-pitr/*.cpp
│   ├── scripts/linux/*.sh
│   └── docs/整合/28–31*.md
├── MANIFEST.md                # 本文（证据）
├── SHA256SUMS                 # 66 行 GNU 格式（机器校验）
├── FILELIST.tsv               # 66 行 path/bytes/mtime/sha256（证据）
├── TREE.sha256                # files/ 的 checksum-of-checksums（机器校验）
├── MAC.txt                    # 记录完整性链（机器校验，§4）
├── DRYRUN.log                 # 恢复 dry-run 记录（证据）
└── _meta/                     # 生成器与日志（证据，不参与恢复）
    ├── baseline.py            # capture/seal/verify 三合一工具（python3）
    ├── stepA.log              # capture 关键事实
    ├── verify.log             # 独立复验结果
    ├── workspace_compare.log  # 逐文件 SAME/DIFF（vs 工作区）
    ├── dryrun_diff.log        # 逐文件 SAME/DIFF（恢复 dry-run）
    ├── dryrun_tree_diff.log   # 目录级 diff -r rc
    ├── dir_counts.tsv         # 按目录的文件数/字节数
    ├── guard.tsv              # third_party / cmake / build_support 树指纹（本次不得变化）
    └── keyfacts.tsv           # 冻结事实表（含 tree_digest 与各目录树摘要）
```

### 3.2 恢复命令（人工确认后执行）

```bash
# 0) 前提：确认要回滚到"方向一 C0 之前"；C1–C8 期间新增的文件需按 33_...md §4 清单删除
cd /path/to/bustub-master

# 1) 校验基线自身
cd artifacts/rollback/dir1_c0_20261128 && sha256sum -c SHA256SUMS && cd -

# 2) 先给当前树留后路（临时目录，非持久）
mkdir -p /tmp/dir1_pre_restore && cp -a src test tools scripts docs /tmp/dir1_pre_restore/ 2>/dev/null || true

# 3) 覆盖恢复（只覆盖，不删除；66 个文件）
cp -a artifacts/rollback/dir1_c0_20261128/files/. ./

# 4) 恢复后复验（期望 RESULT: PASS）
python3 artifacts/rollback/dir1_c0_20261128/_meta/baseline.py verify

# 5) 重新配置 + 快回归（test/CMakeLists 用 GLOB_RECURSE，必须 reconfigure）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
bash scripts/linux/ci.sh --quick
```

> 注意：恢复**不做** `git checkout`（本仓不是 git 仓库）；恢复**不删除** C1–C8 新增文件，
> 必须按 [`33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md) §4 的"新增文件清单"逐个删除后再 reconfigure。

---

## 4. `MAC.txt` 是什么（口径必须说清）

- 本基线的机器校验是 **`SHA256SUMS` + `TREE.sha256`**；`MAC.txt` 是**记录完整性链**：
  对 `SHA256SUMS`、`FILELIST.tsv`、`TREE.sha256`、`MANIFEST.md`、`DRYRUN.log` 五个"记录类文件"
  逐个记录 sha256，用于发现**基线目录内记录被单点篡改/丢失**。
- 它**不是密钥型 MAC**：本仓无密钥管理，任何"用仓库内固定 key 做 HMAC"都只是伪安全。
  因此本基线只提供 **完整性（integrity）** 证据，**不声称真实性（authenticity）/ 抗恶意伪造**。
- 复核：`python3 _meta/baseline.py verify` 的 `[4]` 段；**新增/修改任何记录文件后必须重跑 `seal`**，
  否则 `MAC.txt` 与记录不一致（`verify` 会报 BAD）。

---

## 5. 约束与已知局限（诚实登记）

1. **只读**：capture 只读仓库源码，只写本目录；**未修改**任何 `src/`、`test/`、`tools/`、`scripts/`、`CMakeLists.txt`、`docs/` 既有文件，
   **未写** `build/`、`build-linux/`、`build-*`（C0 不构建）。
2. **不是全仓快照**：只覆盖方向一约定的 66 个关键文件；BusTub 内核其余模块、其他 `tools/` 不在内。
   需要全仓时使用 `R0b_20261127`（226 文件，Phase 4 语义）并注意其已过期。
3. **不含删除语义**：恢复只覆盖、不回删。C1–C8 若新增文件（预计：`test/recovery/crash_points_test.cpp` 等），
   回滚必须按方案文档清单手工删除。
4. **不含构建产物/第三方**：`build*/`、`third_party/` 只在 `_meta/guard.tsv` 留树指纹（`third_party` 766 文件、`build_support` 11 文件）。
5. **Windows 工具差异**：本机 `sha256sum.exe`/`diff.exe` 为 winuxcmd 移植版，行为与 GNU 有差异；
   基线校验用 python 复核，`SHA256SUMS` 保持 GNU 格式（见 `DRYRUN.log` §4）。
6. **mtime 不参与恢复判据**：`FILELIST.tsv` 记录 mtime 仅供审计；恢复正确性判据是 sha256。
7. **不生成 patch**：C0 是 before 基线；按既有约定，C8 收口时生成 `R_after` + `patches/`（见 33 §6-C8）。

---

## 6. 证据索引（本目录内）

| 路径 | 内容 |
|---|---|
| `_meta/stepA.log` | capture 全过程关键事实（start/done 时间、文件数、校验、对账、guard） |
| `_meta/verify.log` | 独立复验（SHA256SUMS / 工作区 / dry-run / MAC 链） |
| `_meta/workspace_compare.log` | 66 行逐文件 `SAME/DIFF`（基线 vs 工作区） |
| `_meta/dryrun_diff.log` | 66 行逐文件 `SAME/DIFF`（恢复后 vs 工作区） |
| `_meta/dryrun_tree_diff.log` | 目录级 `diff -r` 的 rc（5 个顶层目录） |
| `_meta/dir_counts.tsv` | 12 个目录的文件数/字节数 |
| `_meta/guard.tsv` | `third_party` / `cmake` / `build_support` 树指纹 |
| `_meta/keyfacts.tsv` | 冻结事实（含 `tree_digest` 与各目录树摘要） |
| `TREE.sha256` | `files/` 的 checksum-of-checksums |
| `MAC.txt` | 记录完整性链（5 个记录文件） |

> 相关文档：[`32_系统SLO与一致性契约.md`](../../../docs/整合/32_系统SLO与一致性契约.md)（不变量 I1–I14）、
> [`33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md)（C0–C8 与文件级改动）、
> [`34_崩溃矩阵与恢复语义.md`](../../../docs/整合/34_崩溃矩阵与恢复语义.md)（P/F/S/I/A 崩溃点与测试名）。
