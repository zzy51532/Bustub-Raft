# R3_after 回滚基线 MANIFEST — R3_after_20261127

> **文档编号**：`R3_after`（doc17 §6.5 基线链 `R0b → R1 → R2 → R3 → R4a → …` 中的 **R3**，由 **S4-B0-2 BL** 固化）。
> **上游依据**：`docs/整合/17_Phase4后续执行计划.md` §6.5/§9.1；`docs/整合/18_Phase4终审.md` §11.3-5/6；
> `docs/整合/19_S4入口终审.md` §8.4、§11.2、§12；lead 2026-11-27 15:22 确认的 227 文件口径 + pre-T05T 时点。
> **一句话**：本目录是 **2026-11-27 15:24:41 +0800 工作区（S4 入口、T05T 之前）** 的只读文件快照——
> **227 文件 = R0b 226 + `src/include/replication/client_messages.h`**；配套 `artifacts/rollback/patches/`
> （R0b→R3 全量补丁 + b9/t17f/t02w 链 + T05T 增量）与 **227/227 恢复 dry-run**，登记为 S4a（T07）的 `R4a_before = R3_after`。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `R3_after_20261127` |
| 创建时间 | 快照捕获 `2026-11-27 15:24:02 +0800` → 哈希完成 `2026-11-27 15:24:41 +0800`；校验/dry-run 2026-11-27 15:25:20–15:26:15；补丁重放 2026-11-27 15:32:17 +0800；本 MANIFEST 生成 `2026-11-27 15:44:12 +0800`（Asia/Shanghai，CST +0800） |
| 创建者/角色 | `baseline-keeper`（S4-B0-2 BL；lead 2026-11-27 15:17 指派；15:22 确认口径） |
| 写范围 | 仅 `artifacts/rollback/R3_after_20261127/**`、`artifacts/rollback/patches/**`、`artifacts/ci/t02w_post_t06/residue/**`（接收根目录残留日志）；未写源码/CMake/build/docs。 |
| 仓库根目录 | Windows `C:\Users\Administrator\Desktop\bustub-master`；Git Bash `/c/Users/Administrator/Desktop/bustub-master`；WSL `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 基线目录 | `artifacts/rollback/R3_after_20261127/` |
| 覆盖范围 | 与 R0b 相同的 **13 个目录**（逐目录见 §1.2）；`files/` 内为 **227** 个源文件副本 |
| distinct 文件数 | **227**（`find files -type f` 实测；227 文件口径见 §1.3） |
| 总字节数 | **2426929**（R0b 为 2384238，Δ +42691） |
| 校验结果 | `sha256sum -c SHA256SUMS` → **227 OK / 0 FAILED**；恢复 dry-run → 独立恢复 **227 OK / 0 FAILED**；补丁重放：`git apply` 正向 227/227、反向 226/226；WSL GNU patch 2.8 正向 227/227、反向 226/226 逐字节一致 |
| 与 R0b 的关系 | R0b 226 文件：**211 同 / 15 变 / 0 缺**；另 **+1 新增** = 227。16 路径变更集见 §4、§8.1；R0b 保持只读，不覆盖。 |
| 状态 | ✅ **S4a `R4a_before`**（pre-T05T 口径；T05T 增量登记 §9.2，T07 前用补丁叠加）。R0b 仍是更早的整体回滚点（回到 pre-T04）；R3_after 是 S4 的即时 before。 |

### 1.1 目录内容（哪些用于恢复，哪些只是证据）

| 路径 | 性质 | 说明 |
|---|---|---|
| `files/` | **恢复用** | 227 个源文件，镜像仓库相对路径（如 `files/src/replication/tcp_transport.cpp`）；恢复时只复制本目录 |
| `MANIFEST.md` | 证据 | 本文：基线信息、文件清单/SHA256、guard 哈希、变更集、补丁、恢复命令、已知漂移/偏差登记 |
| `SHA256SUMS` | 证据/机器校验 | 227 行 GNU `sha256sum` 格式，路径前缀 `files/`，供 `sha256sum -c` 直接使用 |
| `FILELIST.tsv` | 证据 | 227 行原始数据：相对路径、字节数、mtime、SHA256 |
| `DRYRUN.log` | 证据 | 恢复 dry-run 命令与结果（含与工作区差异的逐条归因） |
| `_meta/` | 证据 | 生成器脚本、捕获/漂移/guard/patches 日志、被排除文档副本（**不参与恢复**） |

### 1.2 覆盖的 13 个目录（R0b 口径对账）

| # | 源目录（仓库相对路径） | R0b 文件数 | R3 文件数 | R0b 字节 | R3 字节 | 覆盖内容 |
|---|---|---|---|---|---|---|
| 1 | `src/include/replication/` | 36 | 37 | 137064 | 153118 | 复制层头文件：TCP 传输 / Raft 节点与状态 / 快照 / WAL / RPC / 端口抽象 / client_messages |
| 2 | `src/replication/` | 20 | 20 | 276269 | 293199 | 复制层实现：tcp_transport.cpp / raft_node.cpp / snapshot_* / wal_* 等 + CMakeLists |
| 3 | `src/bustub_replica/` | 5 | 5 | 65456 | 65741 | SQL 复制服务与存储引擎适配：sql_replica_service / bus_tub_storage_engine / sql_command |
| 4 | `src/include/bustub_replica/` | 6 | 6 | 14636 | 14638 | SQL 复制服务头文件：Port、StorageEngine、SqlReplicaService、SqlStateMachine |
| 5 | `tools/` | 47 | 47 | 300760 | 301678 | 全部工具源码与 CMakeLists：bustub-replica / bustub-sql-client / raftctl / replicationd 等 |
| 6 | `test/replica/` | 7 | 7 | 62122 | 62122 | Phase 4 P0 回归、Raft 节点/状态、SQL 命令/状态机、端口测试（7 个 cpp） |
| 7 | `test/recovery/` | 34 | 34 | 276126 | 284628 | 快照 / 恢复 / PITR / 故障注入 / durability / crash matrix 等（34 个文件） |
| 8 | `src/catalog/` | 5 | 5 | 20866 | 20866 | catalog / schema / column / table_generator |
| 9 | `src/storage/table/` | 4 | 4 | 18164 | 18164 | table heap / table iterator / tuple |
| 10 | `src/storage/index/` | 6 | 6 | 44524 | 44524 | B+Tree index / hash index / index iterator |
| 11 | `src/concurrency/` | 5 | 5 | 48826 | 48826 | lock manager / transaction manager / watermark |
| 12 | `scripts/linux/` | 33 | 33 | 100476 | 100476 | Linux 构建、CI、备份/恢复、诊断、lint 文档、labs 等脚本 |
| 13 | `docs/整合/` | 18 | 18 | 1018949 | 1018949 | 00–17 整合文档（与 R0b 逐字节一致；18/19 见 §1.3 排除项） |
| — | **合计** | **226** | **227** | **2384238** | **2426929** | 与 `files/` 实测一致（`find files -type f` / `FILELIST.tsv`） |

### 1.3 227 文件口径与排除项（docs/18、19）

当前 13 目录实测共 **229** 个文件 = R0b 226 + `client_messages.h` + `docs/整合/18_Phase4终审.md` + `docs/整合/19_S4入口终审.md`。
按 lead 2026-11-27 15:22 确认（并匹配 doc19 §11.2 的“`R0b_to_R3.full.patch` 含 16 路径”验收口径），本基线采用 **227 口径**：

- `files/` = **R0b 的 226 个文件 + 1 个新增源文件**（`client_messages.h`）；
- `docs/整合/18_Phase4终审.md`（R0b 后新增，2026-11-27 09:47:48，T03/Gate-A 终审）与
  `docs/整合/19_S4入口终审.md`（2026-11-27 15:16:40，本次 S4 入口终审，即 S4-B0-2 任务依据）**不纳入回滚快照**，
  原因：① 属只读审计证据而非代码回滚对象；② doc19 自身仍在被 lead 收口/追加 G2 记录，纳入会立即漂移；
  ③ 排除后 R0b_to_R3.full.patch 恰为 16 路径，符合 doc19 §11.2。
- 两篇文档在抓取时点的**逐字节副本**另存于 `_meta/post_r0b_docs/`（可独立 `sha256sum -c`），不参与恢复：

| 排除文档（抓取时点副本） | SHA256 |
|---|---|
| 18_Phase4终审.md | `7164dc1f80e6d1416e467478e9b56cd885ea3965e3ca459407e8fa962fed985c` |
| 19_S4入口终审.md | `d8542613519aae2bcbc31bec4665840522289583790eb6adac200de620d1eeed` |

> 若按“13 目录全量（229）”口径恢复/审计，把 `_meta/post_r0b_docs/*.md` 复制回 `docs/整合/` 即可。

### 1.4 抓取时点、并发说明与证据交叉验证

- **抓取窗口**：`2026-11-27 15:24:02 +0800`（开始捕获）→ `2026-11-27 15:24:41 +0800`（复制完成）→ 15:24:41 复核；227/227 staging 与工作区逐字节一致，**抓取窗口内 0 漂移**（`_meta/driftA.tsv` 仅表头）。
- **并行任务**：S4-B0-1（T05T）于 **15:25:04**（即本快照抓取完成之后）开始写 `tcp_transport.h`/`tcp_transport.cpp` 并新增
  `test/replica/s4_lifecycle_regression_test.cpp`。**本基线按 lead 指示取 pre-T05T 的 S4 入口树，不等待 B0-1**；T05T 增量登记 §9.2。
- **交叉验证（B0-1 自带 before 备份）**：`artifacts/ci/fix-t05t/baseline/tcp_transport.{h,cpp}.orig` 的 SHA256 与本基线 `files/` 中同名文件
  **逐字节一致**（`1c5fc1c3…` / `98082955…`）——独立证明本快照确为 T05T 写入前的状态（详见 §9.2）。

---

## 2. 校验（验收命令与实测结果）

### 2.1 基线完整性（副本逐字节自校验）

```bash
cd artifacts/rollback/R3_after_20261127
sha256sum -c SHA256SUMS   # 实测：227 OK / 0 FAILED
```

原始输出：`_meta/verify_self.log`（生成时）与 `_meta/final_verify.log`（收尾复验 227 OK / 0 FAILED @ 2026-11-27 15:39:12 +0800）。

### 2.2 恢复后对工作区校验（在仓库根执行）

```bash
cd <repo-root>
sed 's#  files/#  #' artifacts/rollback/R3_after_20261127/SHA256SUMS | sha256sum -c
# 期望：227 行全部 OK（前提：工作区处于 R3_after 状态）
```

> 注意：**B0-1 已完成后的当前工作区**直接跑会显示 `224 OK / 2 FAILED`（`tcp_transport.h/.cpp` 已被 T05T 修改）——
> 属已登记漂移（§9.2）。要么先按 §7 恢复 R3_after，要么用 §9.2 的 `R3_after + T05T_on_R3_after.diff` 口径核对。

### 2.3 恢复 dry-run（已完成）

| 步骤 | 命令 | 实测结果 |
|---|---|---|
| ① 复制到临时目录 | `cp -a files/. <tmp>/.dryrun_restore/` | 成功 |
| ② 临时树校验 | `cd <tmp>/.dryrun_restore && sed 's#  files/#  #' ../SHA256SUMS \| sha256sum -c` | **227 OK / 0 FAILED**（`_meta/dryrun_restored.log`） |
| ③ 与工作区逐目录对比 | `diff -r <tmp>/.dryrun_restore/<dir> <repo>/<dir>` × 13 目录 | 3/13 目录有差异，且**全部可归因**（见下）；逐文件 `cmp`：225/227 一致，2 个差异 = 抓取后 B0-1 写入的 `tcp_transport.h/.cpp`（§9.2） |

**差异归因**（无“基线自身与抓取源不一致”的差异）：

| 目录 | 与工作区差异 | 归因 |
|---|---|---|
| `src/include/replication` | `tcp_transport.h`（B0-1 15:25:04 写入） | 抓取后并发写入，登记 §9.2 |
| `src/replication` | `tcp_transport.cpp`（B0-1 15:25:33 写入） | 同上 |
| `docs/整合` | 工作区多 `18_Phase4终审.md`、`19_S4入口终审.md` | 排除项，§1.3 |
| 其余 10 个目录 | 无差异（含 `diff -r` rc=0） | ✅ |

> 结论：**dry-run 通过**——快照可独立恢复且 227/227 SHA256 OK；与工作区的差异 100% 归因于“抓取后 B0-1 写入 + §1.3 排除项”，0 个非预期差异。B0-1 完成后的最终漂移清单见 §9.2 / `_meta/post_b0_1_drift.tsv`。

### 2.4 doc19 §11.2 验收对照

| §11.2 验收项 | 要求 | 实测 | 结论 |
|---|---|---|---|
| R3 全量快照 | 227 文件 | 227 文件（= R0b 226 + client_messages.h；§1.3 口径） | ✅ |
| `sha256sum -c` | 227 OK | 227 OK / 0 FAILED | ✅ |
| 恢复 dry-run | 通过 | 独立恢复 227 OK；13 目录差异 0 个非预期（§2.3） | ✅ |
| `patches/` | 存在 | `artifacts/rollback/patches/`（full + b9 + t17f×2 + t02w + T05T + README + SHA256SUMS） | ✅ |
| 补丁可反向应用 | 可正/反向 | WSL GNU patch 2.8：正向 227/227、反向 226/226 逐字节一致；Windows `git apply [-R]` 同 | ✅ |
| R0b→R3 补丁 | 至少 `R0b_to_R3.full.patch`，含 16 路径 | 16 段（15 修改 + 1 新增），83688 B（§6.2） | ✅ |
| b9 / t17f / t02w 补丁 | 收回/复制入库 | `patches/b9.patch`、`patches/t17f/*.patch`、`patches/t02w_fix.diff`（§6.1） | ✅ |
| 根目录无测试残留 | 清理 `test_logreplication.log` | 已移入 `artifacts/ci/t02w_post_t06/residue/` 并登记（§8.4） | ✅ |
| 登记 5 项偏差 | doc19 §2.4 | §8.2 逐项登记（4 项待追认 + 1 项已闭环） | ✅ |
| `R4a_before` 登记 | `R4a_before = R3_after` | §9.1 登记为 `R3_after + T05T_on_R3_after.diff`（§9.2） | ✅ |

---

## 3. 文件清单与 SHA256（227 个）

- 下表路径 = 仓库相对路径 = `files/` 内相对路径；SHA256 为副本实测值（与源文件抓取时逐字节一致，§5.3）。
- 机器可读版本：`SHA256SUMS`（`hash  files/<path>`）与 `FILELIST.tsv`（含 mtime）。

| # | 仓库相对路径（= files/ 内相对路径） | 字节数 | SHA256 |
|---|---|---|---|
| 1 | `docs/整合/00_总纲.md` | 6732 | `591b11f8e4555ba97359ab55cd87cde1554fd552e18c58496b1ee7e1de68a971` |
| 2 | `docs/整合/01_Linux学习与排障.md` | 90532 | `8f170663ab9d878376b67621b9e71f1737b6c3f044c941f8b5d11d7dd64dfcfd` |
| 3 | `docs/整合/02_BusTub内核学习.md` | 172132 | `c31c137dd4e4aca41d1f4ed4426794f06bdc8356719c5b343a568da6dc9f72bc` |
| 4 | `docs/整合/03_分布式与Raft.md` | 133237 | `2011c0bacf0e0f7511ec2b8a25805c0a62a0788729a5031f6891744aa5bb9f43` |
| 5 | `docs/整合/04_面试与论文.md` | 68719 | `d7d46b1573f630e81e5d0ad3cabf8d7424de9fffdf9081efb7386b89f44253c3` |
| 6 | `docs/整合/05_资料正确性核对报告.md` | 6975 | `3cd08ca1226559d9499b78ea841426ec1ffa3bf231f01571fe538dcabf4223bc` |
| 7 | `docs/整合/06_BusTub与复制层更紧集成空间.md` | 10940 | `6633dbf41a4017903a1a7107a5203587ef5e6bdadcc00271687dd4b1fd931d06` |
| 8 | `docs/整合/07_Step1-4具体实施方案.md` | 21383 | `d1fc3c599f58156e1866ad3195860646acd5ec2a36c15e278db4c3197427e01e` |
| 9 | `docs/整合/08_项目修改清单_Step1-3.md` | 15162 | `36d1f5706c35e46d49783ffe933f6362333ab7ba453d61583cef31e4088c6d98` |
| 10 | `docs/整合/09_系统总体框架与设计模式改造分析.md` | 19667 | `8298150c217d53bb0b4e417b257a75fa0ae2d85a9ef62be3aca6382877568e55` |
| 11 | `docs/整合/10_PortsAdapters具体改造方案.md` | 24534 | `7dd2be0271c88747ad05766b561664163276e751fa361f036928756b3ccf0988` |
| 12 | `docs/整合/11_Phase1-6检查与剩余问题.md` | 8710 | `3d15695e353f0d1ce1c20b62c2dab828174542ca25f896cedec644a0c5b5fd9a` |
| 13 | `docs/整合/12_RaftNode拆分方案.md` | 69957 | `2d5f2b922c6704c1b4f30986189cc15b2c1274117fdd333834868c430cc95126` |
| 14 | `docs/整合/13_RaftNode风险审查.md` | 70195 | `1890b5a80ddd46be907a01765df83aae26ab5ceaca55f2de61f51a753db37b41` |
| 15 | `docs/整合/14_Phase4已完模块审核.md` | 58728 | `caaf43b361cabcee4f1b42caa416f41587159a0165dac5bf976f4847b269a592` |
| 16 | `docs/整合/15_Raft锁序与线程契约.md` | 90334 | `e703ae93dbe25d8b24b11043845593749295dd8213292146a8a8f1252499e39e` |
| 17 | `docs/整合/16_Phase1-4修改文件清单.md` | 52593 | `b6b6676181bd1a7664c0b5f22c0853274a4b3c967856cd4adb4805778cbef243` |
| 18 | `docs/整合/17_Phase4后续执行计划.md` | 98419 | `743545961ee88c23f6be207cdb0afd6f6426eeee40c4650799ece7ff5561b0f9` |
| 19 | `scripts/linux/Dockerfile` | 612 | `9e263f5154dd44a7d70ead0b87660d392587a9335e5dc7430b3fb143cf4da9bf` |
| 20 | `scripts/linux/IMPROVEMENTS.md` | 12844 | `b849b0e965bb0d1eaac9ea2c22a72eb984ba67af25b01ce1e528401921147a6c` |
| 21 | `scripts/linux/README.md` | 4827 | `e0de5044c8c4b0d33397e74ad752c3e4339b4ea237539e00b959535a9149fd1c` |
| 22 | `scripts/linux/backtrace.sh` | 291 | `7eebc0920ed8c1341e7df84994857e3bcb67e03094230207b891cfe13f4b3fd4` |
| 23 | `scripts/linux/backup_snapshot.sh` | 3957 | `350bf4e54074916223965e9af5d4e6a37f63b03c5faba816edd647dc260990ce` |
| 24 | `scripts/linux/backup_sql_snapshot.sh` | 1462 | `629681ca3901861fcb33412d135cabbcf7c99a787547e58d8a446eb078e2de27` |
| 25 | `scripts/linux/build.sh` | 1400 | `773e48a01ad68a34b4f17274effe3ab92d563e42e8f6930c9f632d5b34959c51` |
| 26 | `scripts/linux/check_layers.sh` | 1779 | `25937d891b7988efa2999de2837acaa8b4298fe99b43fbea5ed64838417eab6c` |
| 27 | `scripts/linux/ci.sh` | 9257 | `0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051` |
| 28 | `scripts/linux/debug_demo.sh` | 409 | `32498d29b6f6596e67de59a01499f68564ad646e5c6df6d6dd4b539fad30f41d` |
| 29 | `scripts/linux/diag_threads.sh` | 713 | `803dede17ab7a197e701f62a5443fae47f0f1713844610be1092726a7a84837d` |
| 30 | `scripts/linux/format_check.sh` | 1132 | `0ccb77bc3ebaf1887457c11be9a13bcf8c2366a644c6da4492b08049b431e489` |
| 31 | `scripts/linux/labs/README.md` | 3028 | `1a75c2b917b778a049c05ceb108061ea5e29e550dde5a6d4283c33f6494be7c6` |
| 32 | `scripts/linux/labs/fault_lab.sh` | 10482 | `08b3120b0be717f4afa18b9a39d278032ad5f5007a0bd4b20a6875e65e86b3b0` |
| 33 | `scripts/linux/labs/linux_lab.sh` | 10114 | `b1e7ec9c33f41f5ad8c3d335cb90c2f929b8dc3c1f16dd4422e70528a42d7622` |
| 34 | `scripts/linux/labs/run_tsan.sh` | 549 | `00ffb716081178ea74a8b9ab5ef2d9c8d29aa7c7de9b9cc56bd1f9ad26751ddb` |
| 35 | `scripts/linux/lint_docs.sh` | 202 | `a665f182e73358952f063bde63ee476c5ad6c74e4058f8117b3ae7c7a7aecf11` |
| 36 | `scripts/linux/pitr_restore.sh` | 1772 | `7270822b61f299172075f358c85cc11ad0df24b29e7c4574212e76e45572064a` |
| 37 | `scripts/linux/pitr_truncate_wal.py` | 2838 | `18254a07615eb2be9b431949a9188dac086c737715d4ca8e0abe61f034a3b746` |
| 38 | `scripts/linux/provision_and_build.sh` | 1118 | `5de0489e4f373e0679a042dbcdd573eb746f0aa47d096cd445e3f5472e3f3a0d` |
| 39 | `scripts/linux/rebuild_sql_replica.sh` | 3093 | `4db993144c9fb236781c99d728ef7cf3cf49a5f9b63b82b64a8a95a28547391c` |
| 40 | `scripts/linux/restore_snapshot.sh` | 1761 | `60450b3e11703852128409c1e36a3c88c91e39f8fc8a48dcf6c868b5ad3760e0` |
| 41 | `scripts/linux/run_demo.sh` | 428 | `3c1f3e7d2cc09e18ce4030e3fdd37fa0fb53a0777cb453a46785915fad651fc5` |
| 42 | `scripts/linux/run_pinned_cluster.sh` | 1819 | `8ef6e69ef73f439f0d314b0563778f0c42c8d481df341c8462433d3457290e5b` |
| 43 | `scripts/linux/run_smoke.sh` | 350 | `1cc85f9ff4fc985b3eb38118508ee01053c3bab4c5eb3d2783cfe621405fdf4c` |
| 44 | `scripts/linux/run_tests.sh` | 1574 | `5a2fd852bcf3b32eb4c2473d436b777c8907159c20adc9f359226effcf015420` |
| 45 | `scripts/linux/showcase.sh` | 1114 | `7641d842060d691ba258666f69a6dab15d44f83586c5d11b9fdc134ce0a9d4dd` |
| 46 | `scripts/linux/sync_archive_object_store.sh` | 1020 | `3f22da71505596964952026357cf2cf630996c26d7f9f2f6dc265b90f6329801` |
| 47 | `scripts/linux/tools_inventory.sh` | 1132 | `78c3e70b49ae6810e8a5fb7605c15f561a11200c7e092ee71635f0c58ce70fd9` |
| 48 | `scripts/linux/verify_backup.sh` | 4361 | `1b860442076be715d9525453103477315d6e9a501b2e976fd0bb9d7ac082a655` |
| 49 | `scripts/linux/verify_p4.sh` | 6711 | `dc603846e240da484054febd188f11ddf65208d310cdd169097d9cd0632c4daf` |
| 50 | `scripts/linux/verify_p5.sh` | 6170 | `ec16d4ff2aab540b30d001df02b3ba497654a05bbeada54199df586757613c24` |
| 51 | `scripts/linux/watch_fenced_sql_replica.sh` | 2157 | `f9d775cda555766af7d62fd1b2ead153cf10b615d2c45e18d5eb6000c539078e` |
| 52 | `src/bustub_replica/CMakeLists.txt` | 240 | `1b4fe41fce118f279f0f57efe91d6e3c8408f39596643ec6ecc7bbbd6727237d` |
| 53 | `src/bustub_replica/bus_tub_storage_engine.cpp` | 13785 | `152e8645ab0504f04190c21ee8e2e2349dc0fa707b693658f17b70174e29e7b4` |
| 54 | `src/bustub_replica/sql_command.cpp` | 6355 | `de354b409b708897b1fb0fe22c8ba74041eb73afb566ad01376b8546a4b38b7a` |
| 55 | `src/bustub_replica/sql_replica_service.cpp` | 13322 | `7de1f36a5b6b85a124254167173c77132108a8193251cc0f63d7962d5f02f236` |
| 56 | `src/bustub_replica/sql_state_machine.cpp` | 32039 | `352c7c167441d85b7fd216a68ad3e33366ceaaa5195e6ef09d90f283793812bf` |
| 57 | `src/catalog/CMakeLists.txt` | 211 | `7c6557a6eca9ab41395c45cfb8451b564dafe8a1b6f2a3d516e97c6602ab44dc` |
| 58 | `src/catalog/catalog_checkpoint.cpp` | 10152 | `dffb065419a8c6d87146fc1e466d384e3d0585d959570e6b8d11739391a532ec` |
| 59 | `src/catalog/column.cpp` | 1128 | `b9dc62faae497bc433ead6269c063b452c345bc3a33b451b022203b9f4f2f649` |
| 60 | `src/catalog/schema.cpp` | 2119 | `14728e35b5f2ce0f3680f01b4f558651bea8e054aa4ea57c98b103fbbc51e782` |
| 61 | `src/catalog/table_generator.cpp` | 7256 | `0651639eeebc8eb8fbbeb480a4b615f4e3b482b50e4632b50dacaef0c356f8ce` |
| 62 | `src/concurrency/CMakeLists.txt` | 532 | `79a2f08e37f438221245bc5641009a163804139146a2fffb6e1e3f91d4f20582` |
| 63 | `src/concurrency/lock_manager.cpp` | 26239 | `74ddb95527bef0baa6046d5b8259d2eb0c056ef9607700530011465564b858ea` |
| 64 | `src/concurrency/transaction_manager.cpp` | 15021 | `fc262879c29a73d51d46db81a1b51e1148db99ab6c02b3543f8f21bc385aed47` |
| 65 | `src/concurrency/transaction_manager_impl.cpp` | 5659 | `9db2771b5b9b4b9f4fc103fb3403f1605a511d5ab46d527c8c4ae58f3b2dab68` |
| 66 | `src/concurrency/watermark.cpp` | 1375 | `a143be80c441e286b56d1a7137dcf8392bfad1ba6962004912da18caa1f75505` |
| 67 | `src/include/bustub_replica/bus_tub_storage_engine.h` | 2197 | `e719b0f25266b0325c09ed13eb210a54c7c3b84147c3b1e6d9fe3a135134dc86` |
| 68 | `src/include/bustub_replica/sql_command.h` | 1575 | `b89e8f962addd991de090a0cd479e241061a6173ab958a81716d22ff68ddb690` |
| 69 | `src/include/bustub_replica/sql_replica_service.h` | 2373 | `6124a1a028967c599a6e42145598b8b1505f1da78ad09c0a5bb06611f7321c33` |
| 70 | `src/include/bustub_replica/sql_state_machine.h` | 4905 | `c67b29423ecb82e3ce9e497acd7bacbb084209574d4b5572d269e6e5e6fd388f` |
| 71 | `src/include/bustub_replica/sql_state_machine_port.h` | 1361 | `cbcbe3706a5e7583f5cd908e5f8f3fbc85c46aa25d15cd7425cd260c91120897` |
| 72 | `src/include/bustub_replica/storage_engine.h` | 2227 | `2e37c59d63bbbb5300a8bba185a87728ca1a423cf95823186a2076e4b75a8249` |
| 73 | `src/include/replication/byte_order.h` | 2085 | `14aa167a6a56fbdbacc558a054ca7d57832aba2e5fcafe92cca9fba6fdc170e6` |
| 74 | `src/include/replication/client_messages.h` | 4033 | `3ff37b719dbf2d8500e4834b17c83fb36fcc6d54b0dd82b9b26498f894401ad6` |
| 75 | `src/include/replication/client_transport.h` | 1282 | `5eb33db2939bf6e8c158ca73c8ff06e4beee5f3722db755f76c8c617aed9a112` |
| 76 | `src/include/replication/config.h` | 1772 | `c25ffc1a168b404eb2eb24cfdf3f969d915b227d0802e9573d6bebac28f096e6` |
| 77 | `src/include/replication/crc32.h` | 1074 | `20d69ff12987e42684d08a9187e2a138b2c33d966503408a52845a6273b25409` |
| 78 | `src/include/replication/fault_injection.h` | 3278 | `683e971a14e8511b08a35ab3ab9d7a915fd1df9f6e3af6400beb30112319a130` |
| 79 | `src/include/replication/faulty_raft_transport.h` | 3576 | `94d7a7df82968b5474fdee93ac298ec7c4fb91a073f68b197792c575dd54a1ec` |
| 80 | `src/include/replication/file_util.h` | 2258 | `fa3d6f33eaa164a2e94ecc9e92a4c3bd97d992844ee78248dce987998e25b941` |
| 81 | `src/include/replication/hard_state.h` | 1844 | `d62cd088b47ab2612ff596ef21c4db1290e571da9a00ea15f65cbf17645be7d9` |
| 82 | `src/include/replication/http_server.h` | 1726 | `fea74beafecfde7831c82160e3d6f99112030fb9116ee07b884515355310c6ab` |
| 83 | `src/include/replication/in_memory_raft_transport.h` | 2946 | `fd26a8da5d480a68f607caa847905692582f8f56b52a4985c4b3eb097cd6e419` |
| 84 | `src/include/replication/linearizability.h` | 4279 | `e3c0cc10c1c70067e27fd1d016ddb0fde45d143a53133997ba5880aedf5112f0` |
| 85 | `src/include/replication/log.h` | 2132 | `5070ec24124a3282d43ff30de54c90cd82147b55975bcf2cd236979a149c98f4` |
| 86 | `src/include/replication/log_store.h` | 4282 | `1f173c267ccc1431130b6cd37d536a4e8c72b6cf7ede8ead41158dc4499df150` |
| 87 | `src/include/replication/metrics.h` | 3033 | `afced4952aabc74f0e638354a0a092e6d683cd5973f73c04f80e1befbf6084d5` |
| 88 | `src/include/replication/raft_messages.h` | 2423 | `dc3d2a301641c8b503558dc3bb7982c8b6d74af92404aaab622d0dfc4bbc1ab1` |
| 89 | `src/include/replication/raft_node.h` | 7383 | `fa87a9a24487e837eecf28c973ad50f3505821daabb6183976a6cba0e80a90ac` |
| 90 | `src/include/replication/raft_state.h` | 2950 | `54f61c16afc447e34ec0c3d89e1e69e94d4212a52e6454d4e0a33ca0048e68f0` |
| 91 | `src/include/replication/raft_transport.h` | 1959 | `e7144daf47f71e6c40ff99a47f5aea2cd267824b83c05b9a26a79bc1a3de112c` |
| 92 | `src/include/replication/raft_types.h` | 1146 | `cf746923c9626d3568406b256f12e8af91297a82a83adeccda04c81356c299d2` |
| 93 | `src/include/replication/replicated_wal.h` | 12905 | `39f21b43a2154774acc374f5b5a139d8dd7e8cc5a1e307e60628b3ead9204d75` |
| 94 | `src/include/replication/rpc_metrics.h` | 1810 | `0d99c0c78b979c7f4aba408cd50da2f51edfe129fc6cb1c0ee6166f207f134d6` |
| 95 | `src/include/replication/snapshot_file.h` | 1634 | `aec219f17c5f68a9cbaa2b2c582397ef68e70a633ebf68b3662e8dff707233a0` |
| 96 | `src/include/replication/snapshot_service.h` | 6214 | `b65652d26022df3a4bc248f9194a4cd2793bdf083ee73c2d836f0b17b7d48434` |
| 97 | `src/include/replication/snapshot_store.h` | 3917 | `d8edcf6e4e0db92980fd63727b437d8033f3ab33c2c7724d4b3bc02c5f38479d` |
| 98 | `src/include/replication/startup.h` | 1510 | `99323f11028744ed72ad3d7af7e7c8044d94351728f3b903bb8260aa52dd23bf` |
| 99 | `src/include/replication/state_machine.h` | 9301 | `272297a0fa664a584d868f8729cc2c6d8ba0a30e0cf856e1adf5da01f721d999` |
| 100 | `src/include/replication/state_machine_host.h` | 1442 | `33c0b463ed4af7a6ee6a33e511d442f5a0c27f68b9a42cb47866dca39fa9b8b1` |
| 101 | `src/include/replication/tcp_client_transport.h` | 1671 | `0a6a4558be47cbc303872f5bf03396242a4044dfa8635b2196580c07d56a525e` |
| 102 | `src/include/replication/tcp_transport.h` | 38465 | `1c5fc1c3312e0a6eded733c633410c8f4e981c5a229b38c35dc90d2f6d625ec9` |
| 103 | `src/include/replication/version.h` | 797 | `4ac2c7502230c39b7bb6303ae2bad0b4fe2864d32a6a9b3592c7369a2042997d` |
| 104 | `src/include/replication/wal_entry.h` | 798 | `42e2cdeb44fd5312999f576290b1d6bbb75114fa3733cb1b47d0b04ebdbdca1e` |
| 105 | `src/include/replication/wal_file.h` | 3504 | `64daf0e1b810a9d64cdd73813c5757b7b4a3c784fb08512c3e6d90230534670e` |
| 106 | `src/include/replication/wal_log.h` | 4725 | `d44fe357225d3e905d020fe49baa80778c30d5e7cade2a0c027c765d95bf9135` |
| 107 | `src/include/replication/wal_record.h` | 2221 | `b9c63bd0c455b950fadd78a5b8854204a26be557a40461a64c4bb192deddce2a` |
| 108 | `src/include/replication/wal_storage.h` | 2185 | `4963c0371b59ac9c3bbff8bc2f3799d630ca8dfe73a546d7000a78dc4e0d7490` |
| 109 | `src/include/replication/wal_writer.h` | 4558 | `82b92aeeea674359d84f24ac19cb3989ebab28127f77468c48949c50fe56798d` |
| 110 | `src/replication/CMakeLists.txt` | 474 | `61d73da7c7cb4e46ac10404d4b0371a0be6a39ae85c910c6917b52d54e03a79d` |
| 111 | `src/replication/config.cpp` | 3520 | `e9d4dd2722e422112ae9757dcb913097472c1b795bb116d6f75e644b9e331504` |
| 112 | `src/replication/fault_injection.cpp` | 2371 | `69b31467baeff0ff5f30c19e787cf831046e5e61ebc332d5d3e859625fe75e8d` |
| 113 | `src/replication/file_util.cpp` | 3594 | `7f64fd55d7ff30183ae658c7316ce10b2d91f52e0aadaddcba37fc24713baeeb` |
| 114 | `src/replication/hard_state.cpp` | 2463 | `0b2533b461cb1a7bebecf5a4c3fa41f58b1b9215a954ca7b16ee267a2e46beff` |
| 115 | `src/replication/http_server.cpp` | 5615 | `794ec1fed8106c2ffddfce539a42a4d1d39932e1db5354ec23ee0cd8d9929412` |
| 116 | `src/replication/log.cpp` | 4905 | `969b841ef97a536c77445683c5c720679a044cfb3234cfc8f4a23b82ff14d72f` |
| 117 | `src/replication/metrics.cpp` | 4243 | `6c1ce8593472a6954a932b7277038944108588b92c211af91631f00ed92d39f6` |
| 118 | `src/replication/raft_node.cpp` | 4848 | `7945c25447001c0bfed01941e0c6c4910243f73078835ddaec485f7e019f44d6` |
| 119 | `src/replication/replicated_wal.cpp` | 37181 | `aecfee68f9f8fb4f07e47b630d4f1b80bf2e53dc26f7b57d99b69b2d8be63ca9` |
| 120 | `src/replication/snapshot_file.cpp` | 5195 | `90f646d88ba18debaff35bad74154ef6d8f044cf204374563aa2f47ceece1d33` |
| 121 | `src/replication/snapshot_service.cpp` | 18128 | `299208606336922b780e7949fea7a80ab51a5d50666d61f0e14300adc567ae58` |
| 122 | `src/replication/snapshot_store.cpp` | 18147 | `8e1fbadc14ae6f02ee0a6df0fa2952ed49b8f68667fdc99fe7fb90a339f0b6d4` |
| 123 | `src/replication/startup.cpp` | 5303 | `546b4d44806e466b276cc53ddb899f30e5c0661f30b25de443b47e4f8f785d52` |
| 124 | `src/replication/state_machine_host.cpp` | 1811 | `22eae658f0891f68d7049dcc019d5240fea06f4c46d6332e723b456a7651c818` |
| 125 | `src/replication/tcp_transport.cpp` | 137389 | `980829554c4a6ff8acdb70ffdd40a9608a13fbca899c2e00233e27d7849cef2b` |
| 126 | `src/replication/wal_file.cpp` | 6410 | `82e867533d20446377693d29871029054a5dfefd66b5acda6b0cb5803cca3b9a` |
| 127 | `src/replication/wal_log.cpp` | 19966 | `3350c2da570051c1da15b9d1ddb97145dae55a995eadb0040a047f0c7b106ce9` |
| 128 | `src/replication/wal_record.cpp` | 2654 | `fc63ff4136ee394b2d4644c9cdc97012109f0e6f6ac811111cca1ea6ea54e90c` |
| 129 | `src/replication/wal_writer.cpp` | 8982 | `1d21a3722bef615df439db66ab6cb3a2ec243f11d3f516f63f106d2ef17bfc71` |
| 130 | `src/storage/index/CMakeLists.txt` | 296 | `214df372677d2b722760fa80be08daa678296470ebc452317e72a25a1497c3bf` |
| 131 | `src/storage/index/b_plus_tree.cpp` | 33256 | `0d7bddedff529c8a1570e0c15cab37badd38304fdaf01ca94c567fdc747cc27b` |
| 132 | `src/storage/index/b_plus_tree_index.cpp` | 3151 | `25ceb2c7464fe23d60f75334ee7bc4a882847590f3b2849317f31eee21c64803` |
| 133 | `src/storage/index/extendible_hash_table_index.cpp` | 2393 | `4c8a1a1062731d2cc8477020eadd2f760162ebf3d38db76d670b6eb0338f08a0` |
| 134 | `src/storage/index/index_iterator.cpp` | 2983 | `301faa7124710ba72cd00b9108d9a4d71b7612931c4bc3b4c0924c26c87e527c` |
| 135 | `src/storage/index/linear_probe_hash_table_index.cpp` | 2445 | `7d2d6b34e11947f34b3619acc50a859569173f74e065b8aa2146d2eff1a78186` |
| 136 | `src/storage/table/CMakeLists.txt` | 209 | `132a73cb2d978d80743f6fc8c974047ef2a00913536d92ba2441ffd3d2f8ce47` |
| 137 | `src/storage/table/table_heap.cpp` | 10899 | `ca6a8054bfc0c54603597f35aa54c93abfff1caef1f396752be0525108295e84` |
| 138 | `src/storage/table/table_iterator.cpp` | 2426 | `e3479d1b47cd16ba20a0faa4faf052e27c9b5d7b687e02cbe052125d2b24ccc3` |
| 139 | `src/storage/table/tuple.cpp` | 4630 | `087311ae3b9e6583f11e75d548f3869e9ce39f40722f877aa1df31eb234073ba` |
| 140 | `test/recovery/append_batch_test.cpp` | 6220 | `e195c6a38e44c617c441b67c85b0bdb5b3daf161419526bc775c1b8e0d9e20b8` |
| 141 | `test/recovery/auth_test.cpp` | 2583 | `f6568737654759fee0b0231e8c6df173069494979a52ca698c9c94fcfd64a6c0` |
| 142 | `test/recovery/chunked_snapshot_test.cpp` | 20242 | `caebd90579482ee87e762bf558cecd12c046930b4f5c9ea8e33c6784a47d2fa2` |
| 143 | `test/recovery/cluster_faults_test.cpp` | 7173 | `61dbbb68db8d7ef3dd38d3c206f0881ecc328b12138350c7c8090712edcc7d30` |
| 144 | `test/recovery/compaction_test.cpp` | 8206 | `110991042d00209d90921e106c71afff5cb764f2ad7137e5a60ff4cd014388ac` |
| 145 | `test/recovery/crash_matrix_test.cpp` | 5141 | `6db261743e58c318429405ab83ed78bb8fec406e38fdcedfcf7e5ab5df9aa975` |
| 146 | `test/recovery/dst_sim.h` | 21926 | `b3e35add6d373199f95391a158ac29724dd6b7640707cf6ef140f00293f33fda` |
| 147 | `test/recovery/dst_test.cpp` | 10231 | `fce8e5caf1808965fdd8a925baa06bddc69c0d618d020324963ba9cd7a9a0670` |
| 148 | `test/recovery/durability_test.cpp` | 10647 | `d1e2df538566a0f5f088cdd9d134ae4ca4006005454710777bcd79a0d8cfbc23` |
| 149 | `test/recovery/election_test.cpp` | 4786 | `0cb10be0731a8b4a23d79b5d3b73f80a3e8185035b05dee47b07450b4032638d` |
| 150 | `test/recovery/fault_injection_test.cpp` | 10981 | `281773241ebfe67532de005757d0dd90b8139e6bc68fd4a0e89fe319f0431cd4` |
| 151 | `test/recovery/fault_rpc_test.cpp` | 3932 | `9aa28c35afd7540be4655a895838b985e1471f62254a7268b07ba6b6999dd6a1` |
| 152 | `test/recovery/file_util_test.cpp` | 3010 | `86098f2dec7d512e04af164323cde73a28e9e878f268c51c010e677e27ecd8b1` |
| 153 | `test/recovery/idempotency_test.cpp` | 2087 | `848cb88ef3e31c7a130f92758cb7a012842f3e55306d57cd2df18909829ad162` |
| 154 | `test/recovery/linearizability_test.cpp` | 3386 | `93f3c21da63e9d4651bc4ddcb36f1569a07e65aacf0fd1e91c7e4ad64882d85e` |
| 155 | `test/recovery/log_recovery_test.cpp` | 5069 | `267d4cc29cc17d76e3d723ca50f39a797cc2fe01b096abc76e15c82ce9d3e171` |
| 156 | `test/recovery/log_replication_test.cpp` | 18116 | `646412d0ac8cd795279c2dfd691301a9b078551685f31b03f1564c0dad5add8d` |
| 157 | `test/recovery/log_store_test.cpp` | 2300 | `ab33ece230e379868142f0a34e906d2e442d1c341e80fc3e5e158738f62f96bd` |
| 158 | `test/recovery/log_test.cpp` | 3666 | `ac5064aac06f9b308de9b771393aaa218f1e664592aa3542e6a09faa00942beb` |
| 159 | `test/recovery/metrics_test.cpp` | 9719 | `dc37178dbcca1b8165e05625a628cc10d6b9f2f79509b105b1dd4a028509da36` |
| 160 | `test/recovery/multi_node_test.cpp` | 12155 | `db090f8821d23e8fcee2b9e645c97e82ae62efba3c88c58dfc45a6fc03a82579` |
| 161 | `test/recovery/partition_test.cpp` | 5058 | `870af1c0f9aafcf7e1137fedd521c7a96079d0c05aaf728d51eaf682a722756f` |
| 162 | `test/recovery/prevote_test.cpp` | 8784 | `8a7c76a693fa797d071320e860dc8a63e78b2b715d2d0ee37d0148898970a799` |
| 163 | `test/recovery/recovery_test.cpp.disabled` | 10684 | `0d9febf06d7591237c3b190ba047f3c13b8dddb0004d2d939cfea8d466894c29` |
| 164 | `test/recovery/replication_concurrency_test.cpp` | 4432 | `e8b8dba12a284b92a89502b80bc4a05e05f53cbad47a44d4441cad580edafced` |
| 165 | `test/recovery/replication_protocol_test.cpp` | 16069 | `52e29b553b6265c4b111deb7be034a939a0f347a960782102e16cf73eea56bd8` |
| 166 | `test/recovery/snapshot_state_test.cpp` | 15177 | `5c7ad294bfe50c6fd860605021e0bfde2c559a72522ded6c6b740fb5b5b4ecd0` |
| 167 | `test/recovery/snapshot_test.cpp` | 4931 | `d57b8c04deb7cd2b4654067c8e9264923d20bb10aa8a7c3647a69def74012d8f` |
| 168 | `test/recovery/startup_test.cpp` | 3244 | `37a17e1fe71694b0fdeda87febc8a630abc6062b3f89bf4132fd304760ee75c4` |
| 169 | `test/recovery/symmetric_raft_test.cpp` | 7687 | `2103be53ad39e555c1eaa4d8c114e5b560e635206961b1c4ba9a6fb6e585207c` |
| 170 | `test/recovery/tcp_robustness_test.cpp` | 4276 | `a243ecf59d050f714b23ce558ff8dfe50f0129d0edf017c6dde90c0448472ba9` |
| 171 | `test/recovery/wal_file_test.cpp` | 10559 | `31cd3cdea89ccf68c5fd325b0e4293aea85fd5394eadbc729255d9f84da81c93` |
| 172 | `test/recovery/wal_log_test.cpp` | 19402 | `5f345964d84606188f26a408b23c1f2ba87f07f21a5a67ca1a22a1ed6208fcc4` |
| 173 | `test/recovery/wal_record_test.cpp` | 2749 | `dabeae1cf56d59cab2da481e07fdb3aed1a0b89ac441836402b1bba14bb600c5` |
| 174 | `test/replica/raft_node_test.cpp` | 13679 | `cdc1df4eb726873657d6061c5d2d14953748a89cbe1eccdb3df111d57a14441b` |
| 175 | `test/replica/raft_p0_regression_test.cpp` | 18811 | `f9d41bef80d2f4e44774e7ac1db25ef133bb539c919c8b33a99a9c548e5915b6` |
| 176 | `test/replica/raft_state_test.cpp` | 5108 | `24fac2ca53b49d3d8a843af31ee4c236f4bf9ba7056585c03475ffbe0d81791e` |
| 177 | `test/replica/sql_command_test.cpp` | 2628 | `bc47c59759c4009c9703eae3e493d8dbfb38b4e8e9b0f3e956efc035bdddb3e5` |
| 178 | `test/replica/sql_replica_service_test.cpp` | 2799 | `f3ff808705882cab167010abd3dd7c1b97fb8c6289adcf4945c45568d27adefb` |
| 179 | `test/replica/sql_state_machine_test.cpp` | 16437 | `6546138bcd9d5b892f43f1324240e951517ef1fe259e93881b06800017cbdd96` |
| 180 | `test/replica/transport_port_test.cpp` | 2660 | `a921d6afc2ee2d939fcd0b47837b71b5f009683b70af04c56b2af42974a83c7f` |
| 181 | `tools/CMakeLists.txt` | 949 | `daaf78e8c800aaf9409ce1f671d6315024ba127a75678de905fc952c06302c6c` |
| 182 | `tools/b_plus_tree_printer/CMakeLists.txt` | 261 | `b32a1ea87fdc6862eed2cea47b249bf2cf085a121e78f0c56fe0414ecf5af4e1` |
| 183 | `tools/b_plus_tree_printer/b_plus_tree_printer.cpp` | 4188 | `2b335ae71ab087bbd02c97d4707eedd5c18f6e6c20e256eee53b3e272a792de3` |
| 184 | `tools/backtrace.cpp` | 781 | `62c8a20c44afb221285f734546e2aa27e18fcc5ef7d820d13abbd43480f7c55d` |
| 185 | `tools/bpm_bench/CMakeLists.txt` | 266 | `c7cf4ca354a1ea4faac2dc694312f659faf7cf3eff0cbd78648951c94a4c2c93` |
| 186 | `tools/bpm_bench/bpm_bench.cpp` | 9279 | `7fb93a3b3ab72f784b517e9be3c33c8f7d03349f07d75cc23138b141f607d844` |
| 187 | `tools/btree_bench/CMakeLists.txt` | 212 | `fad48454c37ef78c65b67d4367e1f6866a47f66518fdef67fc71264d29473828` |
| 188 | `tools/btree_bench/btree_bench.cpp` | 8701 | `1e39950937b4d980b09916e036443b863f613734dfeeab0403bdf1e3d6e3836d` |
| 189 | `tools/bustub-replica/CMakeLists.txt` | 133 | `0b2731c88fa57d8c5997bf41f7851aa1591065f8c287c0504c67914f8946ada9` |
| 190 | `tools/bustub-replica/main.cpp` | 15321 | `7814104e1b0c6af7919067ee63ad18ee4c058c4cf2606466d1de19a2c8fc3a14` |
| 191 | `tools/bustub-sql-client/CMakeLists.txt` | 137 | `a41c0559ea3abaaa309a25c64b5a492bc228522a2fb9a64d9ba5bd44c416f37e` |
| 192 | `tools/bustub-sql-client/main.cpp` | 10619 | `471ad99c622322ce08493bd0280fa2e52746be01ed2dcb7f06f391ca90e107ed` |
| 193 | `tools/check-annotations.ps1` | 5195 | `6db93640e135ac81ec9dcbe149e7a8991badb521b0370131b361911791dc300c` |
| 194 | `tools/htable_bench/CMakeLists.txt` | 219 | `a4b00291d62cc2d58fd38aea48e2d6f38634daddf60c735f94f6b73f896e88f9` |
| 195 | `tools/htable_bench/htable_bench.cpp` | 8955 | `b039a7b3488bdda6d2ed29c1585e634539b1a11dffae49dc5509e96c65bcf731` |
| 196 | `tools/lincheck/CMakeLists.txt` | 119 | `79946e5a57ba573769286ffd1bf9a7a6bb07db728180cb75f6a29b90da5bcc55` |
| 197 | `tools/lincheck/lincheck.cpp` | 3658 | `b7fda19b616f4db150f6a01c4732e9705f9952199a82b03e4075c77269abfd19` |
| 198 | `tools/merge-annotations.ps1` | 10083 | `64c46bce6f8ba862f7dcebd6ec882ced1afe2da8fde135c67b12b931b9288a9c` |
| 199 | `tools/nc-shell/CMakeLists.txt` | 209 | `ee7f31cd0431d965ac19b2ae775dda62f6ffa70d8bd458f7c58e676fa1389006` |
| 200 | `tools/nc-shell/nc-shell.cpp` | 7846 | `4bf5390f96a935f6a87ba28cd4177f8c825abc356c6b5b56e92634631627f172` |
| 201 | `tools/pending-corrections.md` | 9596 | `1413a917108b989663abfbfda02ba8e70a690e5bd041ca6e093919d547ef6c89` |
| 202 | `tools/raft-cluster-demo/CMakeLists.txt` | 104 | `9f0588ff9ea68f660321d1ecc1921f3163cc71bfcb879030f8d2e1abb2911184` |
| 203 | `tools/raft-cluster-demo/raft-cluster-demo.cpp` | 9000 | `98dffab637c763e87943d1cefa5c9cc8d8b15aded2f5267bc4ed6aa563f393db` |
| 204 | `tools/raftctl/CMakeLists.txt` | 114 | `4fa76d3e7b48a2911ec68b3a481995d314ef473ec0419e816dae9a9c5a3f972e` |
| 205 | `tools/raftctl/raftctl.cpp` | 12203 | `e037a969ca26c979ba2ac7ae909b2def6f38bf58855a92e1cba9aace9791729a` |
| 206 | `tools/repair-ch9.ps1` | 4497 | `077f3bf4996cb44e30a12a565f1ba68a78688be289a5ff9723dde97200548f83` |
| 207 | `tools/replication-demo/CMakeLists.txt` | 159 | `a9d2da32e6a8ffae49a610cee39b8356e028580568d446f037258a3cb5cea952` |
| 208 | `tools/replication-demo/replication-demo.cpp` | 13789 | `6d85ee9c1a6b03a00ad4dd1faf68df0c07cad1e38bd846cf8940d1588a5331e1` |
| 209 | `tools/replicationd/CMakeLists.txt` | 139 | `aeef1bc3ab2e441821dc640eddca6469eff11c0022baddba2c808e99bd6a52b7` |
| 210 | `tools/replicationd/replicationd.cpp` | 22568 | `8ce6f6e895224b962f0f7df69f2a1b6534dfc37454620d8911a67feaca6d1112` |
| 211 | `tools/shell/CMakeLists.txt` | 517 | `41952d0c018cb7a68ce0b03512918fb1a5e758e811faca67e8af2d2e230bf9ff` |
| 212 | `tools/shell/shell.cpp` | 4343 | `c478b86a2d8a4ade45b37289a522eea2443a7cc221a19ce3a36616442ad78093` |
| 213 | `tools/showcase/index.html` | 14284 | `77696333ad899231e65891ef8c7fca96abe424e4ad160e1784d8c35b5b66dcd8` |
| 214 | `tools/showcase/showcase.py` | 49438 | `53144331bb122ae9d4a911a3ff1af66926538be372d689b49de6c292c4fe4f74` |
| 215 | `tools/sqllogictest/CMakeLists.txt` | 230 | `1e4ae3b7c165f30117f730bd94c7992b5b0da336f9c1e88c4c2114ceddea5553` |
| 216 | `tools/sqllogictest/parser.cpp` | 5540 | `a350443d474bbf15f0e6e6d3502bac5fde0e38c0436dd76b949fe8900855e7cf` |
| 217 | `tools/sqllogictest/parser.h` | 6254 | `573e8655859ca3a62d3cc73ed68b0a3174cc7f677814549d5e9239b4b53f1e51` |
| 218 | `tools/sqllogictest/sqllogictest.cpp` | 16097 | `976c2785f5b94f6b7a928f1045a7bb99461d53394a91fffbb12ad579d6ad352e` |
| 219 | `tools/terrier_bench/CMakeLists.txt` | 221 | `76479c95b5c259ebca6a26cc6b3b5d6cf07c059f18faa26714e2b05d00f903e4` |
| 220 | `tools/terrier_bench/terrier.cpp` | 24894 | `846abf8d69a852a047abf328080c4055dbd77312bf250136d7ef1ecbd8525f1b` |
| 221 | `tools/wasm-bpt-printer/CMakeLists.txt` | 472 | `3449cf6424b9e8884a505b8e3bf9a3191cb565a15663f3a4b4e72867d7fd2212` |
| 222 | `tools/wasm-bpt-printer/extra_files/index.html` | 7734 | `96c8a0ccd28f82dfe5860311eda4d9fdf8c97a685665456f56146ba567419835` |
| 223 | `tools/wasm-bpt-printer/wasm-bpt-printer.cpp` | 3408 | `9fb37a06d0e952e4b4f79f4ea351ac7a395efb74023b59d440a13f48b8ab47dd` |
| 224 | `tools/wasm-shell/CMakeLists.txt` | 436 | `319912efd0243e2f4e3ac23d341c07f75031883df99afebf264d507bf42b6e25` |
| 225 | `tools/wasm-shell/extra_files/index.html` | 6492 | `fcfe8cfd368dc7215480c47d9f781f2a8bef5bea1ebc49b4ec48a2ac2faf0a91` |
| 226 | `tools/wasm-shell/extra_files/vercel.json` | 186 | `fe8afe63fe80521df852c0667c1b7bb3c4425a18f79c4d809a23d466f4e89706` |
| 227 | `tools/wasm-shell/wasm-shell.cpp` | 1832 | `2fe81ef7de175aa846b07d6f6bd517007f19d183d2f0e35be28442a473842e78` |

---

## 4. R0b → R3 变更集（16 路径 = 15 修改 + 1 新增）

### 4.1 变更清单（before = R0b files/，after = 本基线 files/）

| # | 文件 | 归属 | before SHA256 | after SHA256 | 字节（Δ） | 行数（Δ） | doc19 判定 |
|---|---|---|---|---|---|---|---|
| 1 | `src/bustub_replica/sql_state_machine.cpp` | t02w | `38c0fb56f190ad99db4606b6bd140927ed7ebe0771fe6b6576f70f5219a5b111` | `352c7c167441d85b7fd216a68ad3e33366ceaaa5195e6ef09d90f283793812bf` | 31754→32039（+285） | 891→897（+6） | **否**（doc17 范围外；Windows close-before-remove 真 bug 修复 → 偏差 4） |
| 2 | `src/include/bustub_replica/sql_replica_service.h` | T06 | `0039fb2df5056b08223c508607e81914801051ade7b876748ca162868548b4ab` | `6124a1a028967c599a6e42145598b8b1505f1da78ad09c0a5bb06611f7321c33` | 2371→2373（+2） | 73→73（+0） | **否**（doc17 T06 只列输入未列写范围；2 行 include → 偏差 2） |
| 3 | `src/include/replication/client_transport.h` | T06 | `74d3f6fdbbeac942c294a6610c8515391904ee395811490aaec11ee4f39c858d` | `5eb33db2939bf6e8c158ca73c8ff06e4beee5f3722db755f76c8c617aed9a112` | 1280→1282（+2） | 30→30（+0） | 是（改 include client_messages.h） |
| 4 | `src/include/replication/in_memory_raft_transport.h` | T06 | `4cf674c3a0f800e1e3a66bf90c35f3e02f64218823a368b0d8386a5028929d60` | `fd26a8da5d480a68f607caa847905692582f8f56b52a4985c4b3eb097cd6e419` | 2946→2946（+0） | 92→92（+0） | 是（改 include raft_messages.h，内容变 ±0 字节） |
| 5 | `src/include/replication/snapshot_service.h` | T04 | `69b7ddc09cc72e401bfa4910681a006648a869c6bb93ae7f89c11d4933098517` | `b65652d26022df3a4bc248f9194a4cd2793bdf083ee73c2d836f0b17b7d48434` | 4136→6214（+2078） | 110→143（+33） | 是（类型/契约/snapshot_stage_adopted_term_） |
| 6 | `src/include/replication/tcp_transport.h` | T04+T05+T06 | `3c7922105b7e74ba6569090e1b8027423d9e4b31e9e0c27a8a6e35ae7eaf40c4` | `1c5fc1c3312e0a6eded733c633410c8f4e981c5a229b38c35dc90d2f6d625ec9` | 29339→38465（+9126） | 687→738（+51） | 各自范围内（T04 注释 / T05 生命周期/C15 / T06 include+删结构体） |
| 7 | `src/include/replication/wal_writer.h` | T05 | `4abf9338a5379c22acec8a21c27d7565893ab256bdb81b71fa0f0884eb454f47` | `82b92aeeea674359d84f24ac19cb3989ebab28127f77468c48949c50fe56798d` | 3743→4558（+815） | 113→126（+13） | **否**（doc17 T05 写范围外，lead 收口版扩展 → 偏差 1） |
| 8 | `src/replication/snapshot_service.cpp` | T04+T06 | `d87b827ba16f97f696607cfc29f4e5030ec9e05fb7c473c2adf131c1a8cb5791` | `299208606336922b780e7949fea7a80ab51a5d50666d61f0e14300adc567ae58` | 13636→18128（+4492） | 354→435（+81） | 是（T04 全文件；T06 仅 include） |
| 9 | `src/replication/snapshot_store.cpp` | T17/B9+T17F | `7f1dfc741b0b0fff1e51d494ed9281520df46597951ae7f7c0bbfc90f73ea4ec` | `8e1fbadc14ae6f02ee0a6df0fa2952ed49b8f68667fdc99fe7fb90a339f0b6d4` | 15505→18147（+2642） | 487→552（+65） | T17 范围内（B9 r+b）；T17F 为 follow-up（Windows retry 包装） |
| 10 | `src/replication/tcp_transport.cpp` | T04+T05 | `9f664909bf18412d027642cf35c41ae4cc5e0fad6deb693e40adf9c0d5bdb6bb` | `980829554c4a6ff8acdb70ffdd40a9608a13fbca899c2e00233e27d7849cef2b` | 129544→137389（+7845） | 3460→3588（+128） | 是（T04 SnapshotContext/install_base；T05 lifecycle/停机快速失败） |
| 11 | `src/replication/wal_writer.cpp` | T05 | `178411548a9b5ca09d5e2f4351381f234d2a2f19e5fdf68c3599d112ee591778` | `1d21a3722bef615df439db66ab6cb3a2ec243f11d3f516f63f106d2ef17bfc71` | 7031→8982（+1951） | 260→295（+35） | **否**（同上 → 偏差 1） |
| 12 | `test/recovery/chunked_snapshot_test.cpp` | T04 | `23e0b9c43342839c9a101ece925e9068caf53c202f56b4443ce987e529be47a3` | `caebd90579482ee87e762bf558cecd12c046930b4f5c9ea8e33c6784a47d2fa2` | 15230→20242（+5012） | 423→545（+122） | 是（纯新增 4 用例，122+/0-） |
| 13 | `test/recovery/fault_injection_test.cpp` | T04 | `169640ff48461923783bb63bf0615f2c99e8e90dbbb71646c3b5026ca66a07a3` | `281773241ebfe67532de005757d0dd90b8139e6bc68fd4a0e89fe319f0431cd4` | 8100→10981（+2881） | 229→302（+73） | 是（纯新增 T-07 用例，73+/0-） |
| 14 | `test/recovery/snapshot_state_test.cpp` | T17F | `2fcd40ac2041dea95d387108633b40209f709a531006c53b8927d782c5c5f130` | `5c7ad294bfe50c6fd860605021e0bfde2c559a72522ded6c6b740fb5b5b4ecd0` | 14568→15177（+609） | 403→422（+19） | **否**（修改既有测试基础设施；doc17 硬约束 3 字面禁止 → 偏差 3） |
| 15 | `tools/bustub-replica/main.cpp` | T05 | `f9ae524fc4dff81b3216dff51165a2efeff4ea914da34f16c823e9fea3634b93` | `7814104e1b0c6af7919067ee63ad18ee4c058c4cf2606466d1de19a2c8fc3a14` | 14403→15321（+918） | 417→430（+13） | **否**（doc17 T05 写范围外，R-TH-07；doc17 §6.7 原列 Phase 5 → 偏差 1） |
| 16 | `src/include/replication/client_messages.h` | T06 | —（R0b 无） | `3ff37b719dbf2d8500e4834b17c83fb36fcc6d54b0dd82b9b26498f894401ad6` | +4033 | +135 | **否**（方案偏差：新头文件取代“4 类型迁 raft_messages.h” → 偏差 2） |

### 4.2 未变硬约束（本轮不得变化的对象，逐项复核）

| 检查 | 判据 | 结果 |
|---|---|---|
| wire 编解码 | `tcp_transport.cpp` 的 `Encode*/Decode*` 区（前 1078 行）R0b 逐字节一致（doc19 §2.2 复核） | ✅ 本轮变更 hunk 均在 1079 行后 |
| 复制面消息结构 | `src/include/replication/raft_messages.h` 与 R0b 逐字节一致 | ✅ |
| WAL 记录格式 | `wal_record.h` / `wal_file.h` / `wal_log.h` 与 R0b 逐字节一致 | ✅ |
| 快照磁盘格式 | `snapshot_store.h` 与 R0b 一致；`snapshot_store.cpp` 仅 Windows `r+b`/retry 包装，`kManifestVersion = 2` 未变 | ✅ |
| CI 脚本 | `scripts/linux/ci.sh` SHA256 与 R0b 一致（`0c45d61c…`，TARGETS 仍 38） | ✅ |
| 18 个 CMakeLists | 见 §5.1：抓取/复制前后逐字节一致（且与 R0b §5.1 完全相同） | ✅ |
| third_party | 766 文件，树摘要与 R0b 一致 | ✅ |

### 4.3 R0b 交叉校验汇总

| 校验项 | 结果 | 证据 |
|---|---|---|
| R0b 226 路径在 R3 中的状态 | **211 同 / 15 变 / 0 缺** | §4.1 + `_meta/patch_replay.log` |
| R3 侧新增路径 | **+1**（`src/include/replication/client_messages.h`） | §4.1 |
| 关键未变文件（抽样） | raft_messages.h / wal_record.h / wal_file.h / wal_log.h / snapshot_store.h / ci.sh 与 R0b 逐字节一致 | §4.2 |
| 捕捉窗口工作区漂移 | 0（`_meta/driftA.tsv` 仅表头） | §5.3 |

---

## 5. guard 哈希（不复制、但基线窗口内必须保持不变）

### 5.1 `CMakeLists.txt`（根 + 各未快照子目录，18 个）

| # | 仓库相对路径 | 字节数 | SHA256 |
|---|---|---|---|
| 1 | `CMakeLists.txt` | 17225 | `1e2e98878909077b08657945cac89c29b3e76ac64de8a662a1038fce923f3b99` |
| 2 | `src/CMakeLists.txt` | 1605 | `5d41b49316524e639fa320c5eaf00d03ca29a2c3a3f2b5dcbdc73dd34263a425` |
| 3 | `src/binder/CMakeLists.txt` | 348 | `3c8bf102a30634b6b4c84170cfaf80b46690d77984cc8d4c2cf95b33cf6b5bad` |
| 4 | `src/binder/statement/CMakeLists.txt` | 298 | `50b0fa7ac7477151b15f5c1c2770d48bfed1f391f37fe341335feee55b068260` |
| 5 | `src/buffer/CMakeLists.txt` | 291 | `502bff3b5220bddbd2f1a5b3175fff3cba7c810c4b69811f03d34a75e4ba7d56` |
| 6 | `src/common/CMakeLists.txt` | 218 | `46c885a153128a20bf86d708190ca67b40dc9cc2b2299af59fb56a385f4e1cd3` |
| 7 | `src/container/CMakeLists.txt` | 28 | `0dbc40b78713420688b69ab4c640001648d671fafcc4794119e1214666e0ade2` |
| 8 | `src/container/disk/hash/CMakeLists.txt` | 281 | `9389cde7587594a4c5b5a6c86547ea7e62957a1ac00a33de793b298dfc1eac95` |
| 9 | `src/execution/CMakeLists.txt` | 926 | `33b969edec03c2b8220c272fe7247704c14f920e21445c72f1b5de984d5ce07b` |
| 10 | `src/optimizer/CMakeLists.txt` | 553 | `b3aa1e6f1384cb749753d77f0ea4419b7cea7f28b835bf40ab2bc1e37dacc1c7` |
| 11 | `src/planner/CMakeLists.txt` | 322 | `f659410a91f2adb3a024bbf43574706c0965bbddf480e8bf0ce7d0365691bfbd` |
| 12 | `src/primer/CMakeLists.txt` | 271 | `93c46ddcb1e56cab514a08f203ab9054582685810bd3b4f9ea888782ba381ee9` |
| 13 | `src/recovery/CMakeLists.txt` | 430 | `f998e46d16cbc6f4ab9afe095088203a4385141314da6f0e74dc3813b8490264` |
| 14 | `src/storage/CMakeLists.txt` | 94 | `b2bcb114e47efa4a578e626aa1e9ca213499a5c62ccea67b2e69a8f9b78ad132` |
| 15 | `src/storage/disk/CMakeLists.txt` | 224 | `63ebd65bee70fcee664e9aacb88d5f4d1022d520d9899aca44f74af116f20190` |
| 16 | `src/storage/page/CMakeLists.txt` | 527 | `345d49627721769c734ae883bda1a2a121380951d194c67051f67cbeb1b6de22` |
| 17 | `src/type/CMakeLists.txt` | 379 | `094cca391d7093317577f62be0c366b8c35a68c06f9d5d1d9523b62aed030bbe` |
| 18 | `test/CMakeLists.txt` | 5011 | `20c6e38c002de500d8788a3fda58653c63b90696bbe1d3f3c5df5afc1ceda10c` |

### 5.2 `third_party/` 树摘要（不得变化）

```text
文件数: 766（抓取前） / 766（生成后）
摘要命令: find third_party -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum
摘要值:   31831bf03e7b13fc03f24af1f42b2e037f035d96a30edcbb4b02e3efd61d930e
生成后:   31831bf03e7b13fc03f24af1f42b2e037f035d96a30edcbb4b02e3efd61d930e（前后一致 ✅）
```

### 5.3 二次校验（抓取前 vs 完成后）

| 对象 | 抓取前 | 完成后 | 结论 |
|---|---|---|---|
| 18 个 `CMakeLists.txt` | `_meta/guard_before.tsv` | `_meta/guard_after.tsv` | 逐字节一致 ✅ |
| `third_party/` 树摘要 | `31831bf03e7b13fc03f24af1f42b2e037f035d96a30edcbb4b02e3efd61d930e` | `31831bf03e7b13fc03f24af1f42b2e037f035d96a30edcbb4b02e3efd61d930e` | 一致 ✅ |
| 227 个源文件（抓取值 vs 复制完成值） | `_meta/capture.tsv` | `_meta/driftA.tsv` | 227 SAME / 0 DRIFT ✅ |
| 227 个文件（抓取后 vs 当前工作区） | `_meta/capture.tsv` | `_meta/drift.tsv` | 抓取后并发写入（B0-1）已登记 §9.2 |

---

## 6. patches/ 与补丁重放验证

### 6.1 补丁清单（`artifacts/rollback/patches/`）

| # | 补丁 | 字节 | SHA256 | 来源 | 适用跨度 |
|---|---|---|---|---|---|
| 1 | `R0b_to_R3.full.patch` | 83688 | `dd3b62b921459f82c0066f5b269547d4ab36e27d53aa7f1350f9542dcca04080` | R0b files/ ↔ R3_after files/ 全树 diff（本 BL 生成） | R0b ⇄ R3_after |
| 2 | `b9.patch` | 678 | `438e016d1eba079614b1c8c6bf5195abf72d2aac606a06bc90408eeae2498f22` | 收回自 artifacts/ci/b9/b9.patch（T17/B9） | R0b → b9 后 |
| 3 | `t17f/snapshot_store_windows_retry.patch` | 4457 | `cdefe2c13f63da97a157d47fd4777ed3924478bb6d1a9878d07bf45479139b27` | 收回自 artifacts/ci/t17f/（T17F） | b9 后 → T17F 后 |
| 4 | `t17f/snapshot_state_test_per_process_tmpdir.patch` | 1287 | `31cc0c2dd50af9f1ef4c84fccaa0bde355f2f9fb4aca471ff90b3e80dff77ade` | 收回自 artifacts/ci/t17f/（T17F） | R0b → T17F 后 |
| 5 | `t02w_fix.diff` | 3647 | `10b07490e1d9c04d9de5c2a2a4cf2afae62d5374cdb04312b6e4dfcfc3d01d34` | 收回自 %TEMP%/t02w_backup/（t02w） | R0b → t02w 后 |
| 6 | `T05T_on_R3_after.diff` | 31558 | `0c195de5b7134579fa1864f2d3c0b59ab345881da3b33eb07ec8a45e7dd70f64` | 本 BL 生成（R3_after → S4-B0-1/T05T 完成后工作区） | R3_after → B0-1 后 |

> 详见 `artifacts/rollback/patches/README.md`；`sha256sum -c artifacts/rollback/patches/SHA256SUMS` → 6 OK（含 T05T 增量补丁）。

### 6.2 `R0b_to_R3.full.patch`

- 生成方式：R0b `files/` 与 R3_after `files/` 全树 `git diff --no-index --no-prefix a b`（a/b 前缀，路径相对仓库根）；
- 内容：**16 段** = 15 修改 + 1 新增；字节数 83688；
- 未变文件不产生 hunk（211 个）；新增文件 `client_messages.h` 以 `/dev/null → b/…` 形式出现。

### 6.3 重放验证（实测）

| 验证方向 | 工具 | 结果 | 证据 |
|---|---|---|---|
| 正向 R0b→R3 | WSL Ubuntu GNU patch 2.8 | **227/227 逐字节一致** | `_meta/wsl_patch_replay.log`（`RESULT forward_ok=227/227`） |
| 反向 R3→R0b | WSL Ubuntu GNU patch 2.8 | **226/226 逐字节一致**（新增文件被删除，树文件数 226） | 同上（`reverse_ok=226/226`） |
| 正向 R0b→R3 | Windows `git apply -p1` | 227/227；树文件数 227 | `_meta/patch_fwd_apply.log` / `patch_replay.log` |
| 反向 R3→R0b | Windows `git apply -R -p1` | 226/226；树文件数 226 | `_meta/patch_rev_apply.log` / `patch_replay.log` |
| b9→t17f×2→t02w 链 | Windows `patch -p1` | 3/3 文件重放后 SHA = R3_after 当前值 | `_meta/patch_chain_apply.log` / `patch_replay.log` |
| T05T 增量（R3→B0-1 后） | Windows `git apply -p1` | 3/3 文件与当前工作区一致；正向树 228、反向回 227 | `_meta/t05t_patch_fwd.log` / `t05t_patch_rev.log` |
| T05T 增量（R3→B0-1 后） | WSL Ubuntu GNU patch 2.8 | 正向/反向均 PASS（`WSL_T05T_REPLAY_PASS`） | `_meta/wsl_t05t_patch_replay.log` |

### 6.4 本地工具限制说明（非补丁缺陷）

1. **WinuxCmd `patch` 1.2.1**（Git Bash 自带）复算 `R0b_to_R3.full.patch` 时，2 个文件与期望不一致：
   `client_messages.h`（新增文件，被写成 LF 行尾）与 `client_transport.h`（R0b/R3 均为 CRLF/LF 混合行尾）。
   同一补丁在 **WSL GNU patch 2.8** 与 **`git apply`** 下逐字节一致 → **补丁本身正确**，属 WinuxCmd patch 的 CRLF 处理缺陷。
   仓库内回放请优先用 `git apply -p1`/`git apply -R -p1`，或 WSL `patch -p1 --batch`。
2. **`t02w_fix.diff`** 的头部含 `%TEMP%` 原始路径（`git diff --no-index` 产物）：请用 `patch -p1`（WinuxCmd / GNU patch 实测 OK）；
   `git apply` 会因其头部路径报错（不影响内容，已在 patches/README §3 备注）。

### 6.5 使用命令

```bash
# 正向（R0b 树 → R3_after）
git apply -p1 artifacts/rollback/patches/R0b_to_R3.full.patch            # 或 wsl: patch -p1 --batch < ...
# 反向（R3_after 树 → R0b）
git apply -R -p1 artifacts/rollback/patches/R0b_to_R3.full.patch         # 或 wsl: patch -R -p1 --batch < ...
# 单任务链（从 R0b 重放 T17/B9 → T17F → t02w）
patch -p1 < artifacts/rollback/patches/b9.patch
patch -p1 < artifacts/rollback/patches/t17f/snapshot_store_windows_retry.patch
patch -p1 < artifacts/rollback/patches/t17f/snapshot_state_test_per_process_tmpdir.patch
patch -p1 < artifacts/rollback/patches/t02w_fix.diff
```

---

## 7. 恢复命令

> 恢复只使用 `files/`。`_meta/`、`SHA256SUMS`、`FILELIST.tsv`、`DRYRUN.log` 是证据，不参与恢复。
> `cp`/`Copy-Item` 不会删除基线之后新增的文件；严格回到基线状态需另删新增文件（§7.5）。

### 7.1 全量恢复（推荐）

```powershell
cd C:/Users/Administrator/Desktop/bustub-master
Copy-Item -Path ./artifacts/rollback/R3_after_20261127/files/* -Destination . -Recurse -Force
```

```bash
# Git Bash / WSL
cd /c/Users/Administrator/Desktop/bustub-master   # WSL: /mnt/c/Users/Administrator/Desktop/bustub-master
cp -a artifacts/rollback/R3_after_20261127/files/. .
```

### 7.2 恢复单个目录 / 单个文件

```bash
cp -a artifacts/rollback/R3_after_20261127/files/src/replication/. src/replication/
cp -a artifacts/rollback/R3_after_20261127/files/src/replication/tcp_transport.cpp src/replication/tcp_transport.cpp
```

### 7.3 恢复后校验（仓库根执行；期望 227 行 OK）

```bash
sed 's#  files/#  #' artifacts/rollback/R3_after_20261127/SHA256SUMS | sha256sum -c
```

> 期望 227 行 OK；若工作区已含 B0-1 增量，先按 §7.5/§9.2 处理（否则 `tcp_transport.*` 2 行会显示 FAILED）。

### 7.4 同步 WSL 并重建 `build-linux` / Windows 重建

```powershell
powershell -ExecutionPolicy Bypass -File ./scripts/windows/sync_to_wsl.ps1
wsl -d Ubuntu -u administrator -- bash -lc "cd /home/administrator/bustub && cmake --build build-linux -j$(nproc)"
cmake --build build -j 8
```

### 7.5 注意事项

- 恢复 R3_after 会把 `src/replication/tcp_transport.cpp`、`src/include/replication/tcp_transport.h` 等 **16 路径** 还原到 T05T 之前；
  若要叠加 S4-B0-1（T05T）增量，再应用 `patches/T05T_on_R3_after.diff`（见 §9.2）；
- B0-1 新增的 `test/replica/s4_lifecycle_regression_test.cpp` 不会被 `cp` 删除，严格回滚时需手动移走；
- 恢复 `scripts/linux/ci.sh` 会回到 **38 target** 版本（T02/T16 才补第 39 个）；
- 恢复 `docs/整合/` 会回到 R0b 时的 00–17（18 篇），18/19 两篇排除项不会被删除；
- §5 的 guard 对象（CMakeLists、third_party）不在快照内；若怀疑被改，按 §5 的 SHA256 人工核对。

---

## 8. 已知漂移登记

### 8.1 16 路径变更登记（T04 / T05 / T06 / T17 / T17F / t02w）

> 口径：R0b（2026-11-27 08:52:46，226 文件）→ R3_after（2026-11-27 15:24:41，227 文件）的全部源码/测试/工具/脚本变更；
> 归属与越界判定沿用 doc19 §2.1/§2.3。逐文件 before/after SHA256 见 §4.1。
> **注**：S4-B0-1（T05T）的 3 文件增量发生在 R3_after 抓取之后，不属于本 16 路径，单独登记于 §9.2。

| # | 文件 | 归属 | 变更要点 | 是否在任务卡写范围 |
|---|---|---|---|---|
| 1 | `src/bustub_replica/sql_state_machine.cpp` | t02w | t02w Windows close-before-remove（+13/−7 行） | **否**（doc17 范围外；Windows close-before-remove 真 bug 修复 → 偏差 4） |
| 2 | `src/include/bustub_replica/sql_replica_service.h` | T06 | T06 改 include `client_messages.h`（+2 B） | **否**（doc17 T06 只列输入未列写范围；2 行 include → 偏差 2） |
| 3 | `src/include/replication/client_transport.h` | T06 | T06 改 include `client_messages.h`（+2 B 内容变） | 是（改 include client_messages.h） |
| 4 | `src/include/replication/in_memory_raft_transport.h` | T06 | T06 改 include `raft_messages.h`（±0 B 内容变） | 是（改 include raft_messages.h，内容变 ±0 字节） |
| 5 | `src/include/replication/snapshot_service.h` | T04 | T04 类型/契约/`snapshot_stage_adopted_term_`（+2078 B / 110→143 行） | 是（类型/契约/snapshot_stage_adopted_term_） |
| 6 | `src/include/replication/tcp_transport.h` | T04+T05+T06 | T04 注释 + T05 lifecycle/C15 契约 + T06 消息头 include/删结构体（+9126 B / 687→738 行） | 各自范围内（T04 注释 / T05 生命周期/C15 / T06 include+删结构体） |
| 7 | `src/include/replication/wal_writer.h` | T05 | T05 竞态契约 + `stop_latch_`（+815 B） | **否**（doc17 T05 写范围外，lead 收口版扩展 → 偏差 1） |
| 8 | `src/replication/snapshot_service.cpp` | T04+T06 | T04 C1–C5 + T06 include（+4492 B / 354→435 行） | 是（T04 全文件；T06 仅 include） |
| 9 | `src/replication/snapshot_store.cpp` | T17/B9+T17F | T17/B9 Windows `r+b` + T17F Windows retry 包装（+2642 B / 552 行） | T17 范围内（B9 r+b）；T17F 为 follow-up（Windows retry 包装） |
| 10 | `src/replication/tcp_transport.cpp` | T04+T05 | T04 SnapshotContext/install_base + T05 lifecycle/停机快速失败（+7845 B / 3460→3588 行） | 是（T04 SnapshotContext/install_base；T05 lifecycle/停机快速失败） |
| 11 | `src/replication/wal_writer.cpp` | T05 | T05 Submit/Stop 竞态收口（+1951 B） | **否**（同上 → 偏差 1） |
| 12 | `test/recovery/chunked_snapshot_test.cpp` | T04 | T04 新增 4 用例（+5012 B，纯新增） | 是（纯新增 4 用例，122+/0-） |
| 13 | `test/recovery/fault_injection_test.cpp` | T04 | T04 新增 T-07 用例（+2881 B，纯新增） | 是（纯新增 T-07 用例，73+/0-） |
| 14 | `test/recovery/snapshot_state_test.cpp` | T17F | T17F 每进程 `%TEMP%` 前缀（+609 B） | **否**（修改既有测试基础设施；doc17 硬约束 3 字面禁止 → 偏差 3） |
| 15 | `tools/bustub-replica/main.cpp` | T05 | T05 启动失败早退 `shutdown_and_fail`（+918 B） | **否**（doc17 T05 写范围外，R-TH-07；doc17 §6.7 原列 Phase 5 → 偏差 1） |
| 16 | `src/include/replication/client_messages.h` | T06 | T06 新增 9 类型 + `ReplicaStats`（135 行 / 4033 B） | **否**（方案偏差：新头文件取代“4 类型迁 raft_messages.h” → 偏差 2） |

### 8.2 5 项偏差登记（doc19 §2.4，lead 2026-11-27 15:22 指示登记）

**偏差 1** · 对象：`src/include/replication/wal_writer.h`、`src/replication/wal_writer.cpp`、`tools/bustub-replica/main.cpp`

- 事实：T05 实际改写 3 个 doc17 T05 写范围外的文件（WalWriter Submit/Stop 竞态收口；main 启动失败早退 R-TH-07；doc17 §6.7 原列 Phase 5）。自述“按 lead 收口版本”，仓库内无 lead 书面指令。
- doc19 裁决/建议：doc19 §2.3 判“双向越界”；§2.4-1 建议追认（修 R-TH-04/07，证据 `artifacts/ci/fix-t05/`），并把 doc17 §6.7 的 R-TH-04/07 从“Phase 5”改为“T05 已做”。
- 本 MANIFEST 状态：**已登记**（本 BL）；lead 2026-11-27 15:22 指示“登记 5 项偏差”。
- 后续：待 lead 追认 + D1/T16 回填 doc16/17。

**偏差 2** · 对象：`src/include/replication/client_messages.h`（新增）、`src/include/bustub_replica/sql_replica_service.h`

- 事实：T06 实际把 9 类型 + `ReplicaStats` 抽到**新头文件** `client_messages.h`（135 行 / 4033 B），而非 doc17 的“4 个结构体迁 `raft_messages.h`”；`sql_replica_service.h` 不在 doc17 写范围（仅 2 行 include）。结构体 body/wire/ABI 经 doc19 复核未变。
- doc19 裁决/建议：doc19 §2.3 判“方案偏差 + 2 文件越界”；§2.4-2 建议接受新头并回填 doc12/doc17 §1.1-S2d/doc16（原“迁 raft_messages.h”表述作废）。
- 本 MANIFEST 状态：**已登记**（本 BL）。
- 后续：待 lead 确认文件名 + D1/T16 回填；`check_layers.sh` 加 `client_messages.h` 可作 T16 事项（E-04）。

**偏差 3** · 对象：`test/recovery/snapshot_state_test.cpp`

- 事实：T17F 把测试临时目录改为每进程唯一 `%TEMP%/..._p<pid>`（+609 B）；不动断言/用例语义，属 Windows flake 修复。踩 doc17 硬约束 3（既有测试 SHA 不得改）字面。
- doc19 裁决/建议：doc19 §2.3 判“范围外：修改既有测试基础设施”；§2.4-3 建议追认“临时目录按进程隔离，不改断言”，并在 T16 测试 SHA 豁免清单列明该文件。
- 本 MANIFEST 状态：**已登记**（本 BL）。
- 后续：待 lead 追认；T16 豁免清单显式列明（否则 doc17 §6.3“21 个既有测试 SHA 与 R0b 一致”不可能通过，E-05）。

**偏差 4** · 对象：`src/bustub_replica/sql_state_machine.cpp`

- 事实：t02w 修 Windows `sql_state_machine_test` 红测：`SerializeToFile/RestoreFromFile` 关闭句柄后再 remove、remove 用 `error_code` 不抛异常重载（+13/−7；Windows 17/17，Linux 语义等价）。doc17 范围外真实 bug 修复。
- doc19 裁决/建议：doc19 §6.3 判 PASS（范围外真实修复）；§2.4-4 建议追认，并在 doc16 §9.4“被修改文件”清单 +1。
- 本 MANIFEST 状态：**已登记**（本 BL）。
- 后续：待 lead 追认 + doc16 §9.4 回填。

**偏差 5** · 对象：仓库根 `test_logreplication.log`

- 事实：t02w_post_t06 于 12:48 以仓库根为 cwd 跑测试时写出 139264 B / NUL 填充日志；`find src test tools scripts build_support CMakeLists.txt` 不会命中，但污染“源码漂移”审计与基线卫生（doc19 §2.3、E-07）。
- doc19 裁决/建议：doc19 §2.4-5 / §8.4-4 / §11.2：BL 中“移动到 `artifacts/ci/t02w_post_t06/` 或删除，并在 S4 baseline 里排除”。
- 本 MANIFEST 状态：**已闭环**（本 BL）：已移动至 `artifacts/ci/t02w_post_t06/residue/test_logreplication.log`（SHA256 `cd248e1cc2c0a9b30154d49ca21c8cbe35098927e06f6411b863bafdb5ce0c15`，与移前逐字节一致）；仓库根已无该文件；receipt 见 `residue/README.md`。
- 后续：无需后续；R3_after 快照不含该文件。

> 统一说明：偏差 1–4 的“追认”由 lead 在 G2 记录中签认，并在 D1/T16 回填 doc12/16/17（doc19 §11.4 文档轨）；
> 本 MANIFEST 只做**登记**，不改源码、不代表追认已完成。偏差 5 已在本 BL 闭环。

### 8.3 排除项登记

- `docs/整合/18_Phase4终审.md`（`7164dc1f…`）、`docs/整合/19_S4入口终审.md`（`d8542613…`）不纳入 R3_after（§1.3）；
  抓取时点副本与 SHA256 在 `_meta/post_r0b_docs/`。

### 8.4 根目录 `test_logreplication.log` 清理登记（doc19 E-07）

- 处置：**移动**（非删除）至 `artifacts/ci/t02w_post_t06/residue/test_logreplication.log`，receipt 见 `residue/README.md`；
- 源文件 139264 B / mtime 2026-11-27 12:48 / SHA256 `cd248e1cc2c0a9b30154d49ca21c8cbe35098927e06f6411b863bafdb5ce0c15`；移入后 SHA256 **逐字节一致**；
- 仓库根目录自此无测试残留；R3_after 快照（13 目录范围）本就不含根目录文件。
- 附注：仓库根另有 `bustub.log`（0 B，mtime 2026-11-24 21:10），非本轮测试残留，未处置（如需清理请 lead 决定）。

---

## 9. `R4a_before` 与 T05T 增量（S4-B0-1 并行）

### 9.1 登记：`R4a_before = R3_after`

- doc17 §6.5 要求 `R4a_before = R3_after`；doc19 §11.2 要求“`R4a_before` 在 MANIFEST 里登记为 `R3_after`”。**本 MANIFEST 据此登记**：
  `R4a_before := artifacts/rollback/R3_after_20261127/`（pre-T05T 的 S4 入口树，227 文件，16 路径补丁口径）。
- **重要限制**：R3_after 抓取于 **15:24:41**，而 S4-B0-1（T05T）随后写入了 T05T 增量（§9.2）。T07 开工前必须：
  ① 在 R3_after 之上叠加 `patches/T05T_on_R3_after.diff`（**已生成**，见 §9.2；lead 指示“后续 T07 前用 patch 叠加”），
  或 ② 由 lead 决定重取 `R3b_after`。否则 T07 的 before 与真实工作区不一致（回滚粒度缺 T05T 增量）。
  完整口径：**`R4a_before`（真实 T07 前树）= R3_after（pre-T05T 227 文件）+ `T05T_on_R3_after.diff`（3 文件）**。

### 9.2 T05T 增量登记（S4-B0-1，抓取后写入；已完成）

S4-B0-1（T05T）于 **2026-11-27 15:36 完成通知**，实际写集 = **2 修改 + 1 新增**（源码树此后不再改）：

| 文件 | 动作 | R3_after（pre-T05T）SHA256 | B0-1 后 SHA256 | B0-1 写入 mtime |
|---|---|---|---|---|
| `src/include/replication/tcp_transport.h` | 修改 | `1c5fc1c3312e0a6eded733c633410c8f4e981c5a229b38c35dc90d2f6d625ec9` | `998675bbbd714c4d14c3c9a8e5f8b4e381ce2611ab5f3647bf86602e9e682616` | 2026-11-27 15:25:04.266446800 +0800 |
| `src/replication/tcp_transport.cpp` | 修改 | `980829554c4a6ff8acdb70ffdd40a9608a13fbca899c2e00233e27d7849cef2b` | `39c21d7c4ada5ffbd4d7816e5362935829a8cf8dd0a57af8e5bfcf12302bee66` | 2026-11-27 15:25:33.890955900 +0800 |
| `test/replica/s4_lifecycle_regression_test.cpp` | 新增 | —（R3_after 无） | `1b57b815308e01dc68d8255e10509b04e2e5f0e120245de1a1042be462fc1f5b` | 2026-11-27 15:30:41.527045500 +0800 |

> 原始数据：`_meta/post_b0_1_drift.tsv`（MODIFIED=2 / ADDED=1；R3_after → B0-1 完成后工作区，其余 225 个基线文件逐字节未变）。

- **独立交叉验证**：B0-1 自带的 before 备份 `artifacts/ci/fix-t05t/baseline/tcp_transport.{h,cpp}.orig` 的 SHA256 =
  `1c5fc1c3…`（h）/ `98082955…`（cpp），与本基线 `files/` 同名文件**逐字节一致** → 证明 R3_after 确为 T05T 写入前状态。
- B0-1 实际实现：修改 `tcp_transport.h`（C3 setter warning 声明 + `shutdown_done_` 原子化）、`tcp_transport.cpp`
  （`WarnSetterAfterStart` + 10 处 setter 调用 + atomic 读写），新增 `test/replica/s4_lifecycle_regression_test.cpp`；
  doc19 §11.1 原计划的 3 个 `test/recovery/*_test.cpp` 未改（测试落到新文件）——属 B0-1 实现选择，以 B0-1 报告为准。
- **处置（已闭环）**：本 BL 已生成并验证 `patches/T05T_on_R3_after.diff`（3 段，
  31558 B，SHA256 `0c195de5b7134579fa1864f2d3c0b59ab345881da3b33eb07ec8a45e7dd70f64`）：
  Windows `git apply -p1` 正向 3/3、`git apply -R -p1` 反向 3/3；WSL GNU patch 2.8 正向/反向 PASS（PASS，见 `_meta/wsl_t05t_patch_replay.log`）。
  T07 执行者以 **`R3_after` + `T05T_on_R3_after.diff`** 为 before（或由 lead 重取 R3b_after）。

### 9.3 时间线（并发事实）

| 时间（+0800） | 事件 |
|---|---|
| 15:17 | lead 指派 S4-B0-2；要求只写 artifacts/、227 文件、patches、dry-run、清根日志、登记 5 项偏差 |
| 15:21 | `patches/` 建立，收回 b9/t17f/t02w 补丁 |
| 15:22 | lead 确认 227 口径 + pre-T05T 时点 + R4a_before/T05T 增量登记要求 |
| 2026-11-27 15:24:02 +0800 | 开始抓取（227 文件清单 + 逐文件捕获） |
| 2026-11-27 15:24:41 +0800 | 复制完成；staging 与工作区 227/227 一致、0 漂移 |
| 15:25:04 | **S4-B0-1（T05T）开始写 `tcp_transport.h`**（抓取之后） |
| 15:25:20–15:26:15 | SHA256SUMS/FILELIST/guard/dry-run 校验 |
| 15:27 | 排除文档副本落 `_meta/post_r0b_docs/`；根日志移入 `artifacts/ci/t02w_post_t06/residue/` |
| 15:28–15:32 | `R0b_to_R3.full.patch` 生成；git apply / WSL GNU patch / 补丁链重放验证 |
| 15:36 | **S4-B0-1（T05T）完成通知**：实际写集 = 2 修改 + 1 新增（源码树定稿，此后不再改） |
| 2026-11-27 15:39:12 +0800 | 收尾：最终 `sha256sum -c` → 227 OK；生成 `T05T_on_R3_after.diff` 并正/反向重放；B0-1 后漂移登记（MODIFIED=2 / ADDED=1） |
| 2026-11-27 15:44:12 +0800 | 本 MANIFEST 生成（B0-1 已完成；§9.2 已含最终 T05T 增量与补丁） |

---

## 10. 约束与只读证明

- **只写 `artifacts/`**：`artifacts/rollback/R3_after_20261127/**`（新建）、`artifacts/rollback/patches/**`（新建）、
  `artifacts/ci/t02w_post_t06/residue/**`（新建子目录，接收根目录残留日志）；未修改源码/CMake/构建目录/docs。
- **不覆盖现有证据**：`R0_20261127/`（00:22）、`R0b_20261127/`（09:04 后未动）、`artifacts/ci/{b9,t17f,t02w_post_t06,...}` 既有文件均未重写；
  `patches/` 下 4 个收回补丁为**新增副本**（原件保留在原位），并各自记录 SHA256（§6.1）。
- **guard**：18 个 CMakeLists + `third_party/` 树摘要抓取前后逐字节一致（§5）；
- **冻结时点**：源码在 doc19 记录的 11:03:12 后未再改动；本轮 R3 抓取前工作区源码 SHA 与 doc19 附录 A 一致（16 路径 after SHA 对账，§4.1）；
  抓取后仅 S4-B0-1 写入 3 个文件（2 修改 + 1 新增；`_meta/post_b0_1_drift.tsv` 实测 MODIFIED=2 / ADDED=1），无其它源码改动。
- **回滚方式**：删除 `artifacts/rollback/R3_after_20261127/` 与 `artifacts/rollback/patches/` 即可（不影响工作区）；
  若已移动根日志，需由 lead 决定是否复原（receipt 保留在 `residue/`）。

---

## 11. 附录

### 11.1 证据索引（`_meta/`）

| 文件 | 内容 |
|---|---|
| `_r3_stepA_copy_hash.sh` | 生成器 Step A：清单/捕获/复制/无漂移校验 |
| `_r3_stepB_verify.sh` | 生成器 Step B：SHA256SUMS/FILELIST/guard/drift/dry-run |
| `_r3_stepC_patches_replay.sh` | 生成器 Step C：收回补丁 + 生成 full patch + 正向/反向/链重放 |
| `_r3_stepD_manifest.py` | 生成器 Step D：本 MANIFEST + DRYRUN.log |
| `_r3_stepE_finalize.sh` | 生成器 Step E：最终校验 + T05T 增量补丁生成/重放 + B0-1 后漂移 |
| `finalize.log` / `finalize.env` / `final_ts.txt` | 收尾日志、计数（机器可读）与时间戳 |
| `final_verify.log` | 收尾 `sha256sum -c SHA256SUMS` 原始输出（227 OK） |
| `post_b0_1_drift.tsv` | R3_after → B0-1 完成后工作区漂移清单（MODIFIED=2 / ADDED=1） |
| `t05t_patch_fwd.log` / `t05t_patch_rev.log` | T05T 增量补丁 Windows git apply 正向/反向重放 |
| `wsl_t05t_patch_replay.log` | T05T 增量补丁 WSL GNU patch 2.8 复算 |
| `patches_sha_verify.log` | `artifacts/rollback/patches/SHA256SUMS` 校验（6 OK） |
| `_r3_selfaudit.sh` / `selfaudit.log` | 交付自检脚本与结果（48 项验收断言，ALL PASS 见文件尾） |
| `wsl_gnu_patch_replay.sh` | WSL GNU patch 权威重放脚本 |
| `capture.tsv` | 抓取时 227 文件：relpath/bytes/mtime/sha256（t0） |
| `filelist_paths.txt` | 227 条文件清单（排序、排除 docs/18/19） |
| `driftA.tsv` | 抓取窗口副本一致性 + 工作区漂移（仅表头 = 0 漂移） |
| `drift.tsv` | 抓取完成后工作区漂移（B0-1 写入登记，初始 2 行） |
| `guard_before.tsv` / `guard_after.tsv` | 18 个 CMakeLists guard 前后值 |
| `third_party_before.txt` / `third_party_after.txt` | third_party 树摘要前后值 |
| `verify_self.log` | `sha256sum -c SHA256SUMS` 原始输出（227 OK） |
| `dryrun_restored.log` | 恢复树 SHA256 校验原始输出（227 OK） |
| `dryrun_diff.log` / `dryrun_diff.raw.log` / `dryrun_filecomp.log` | dry-run 与工作区比对原始证据 |
| `patch_replay.log` / `patch_counts.env` | 补丁重放汇总与计数 |
| `patch_fwd_apply.log` / `patch_rev_apply.log` / `patch_chain_apply.log` | git apply / 链重放原始输出 |
| `patch_fwd_winuxcmd.log` / `patch_fwd_winuxcmd_bad.txt` | WinuxCmd patch 本地限制复算（2 文件，§6.4） |
| `wsl_patch_replay.log` | WSL GNU patch 2.8 正向/反向重放原始输出 |
| `post_r0b_docs/` | 被排除文档（docs/18、19）抓取时点副本 + SHA256SUMS + README |
| `counts.env` / `dir_counts.tsv` | 计数与校验结果（机器可读） |
| `start_ts.txt` / `hash_done_ts.txt` | 抓取时间戳 |

### 11.2 生成方式（可复现）

- 环境：Windows Git Bash / MSYS bash 5.3.20(1)；`sha256sum`/`stat`/`cp` 为 WinuxCmd 1.2.1；`git`（diff/apply）；WSL Ubuntu GNU patch 2.8（权威重放）。
- 一键复现：`bash artifacts/rollback/R3_after_20261127/_meta/_r3_stepA_copy_hash.sh && bash .../_r3_stepB_verify.sh && bash .../_r3_stepC_patches_replay.sh && python artifacts/rollback/R3_after_20261127/_meta/_r3_stepD_manifest.py`
  （会重建本目录与 `patches/`；仅写 `artifacts/`）。
- 关键动作：13 目录 `find`+排除 2 篇审计文档 → 逐文件 `sha256sum/stat` 捕获 → `cp -p` 复制（保 mtime）→
  副本一致性/工作区漂移校验 → `sha256sum -c` → 临时目录恢复 dry-run → guard/third_party 对账 →
  `git diff --no-index` 生成 16 段 full patch → `git apply`/WSL GNU patch 正反向重放 → 补丁链重放 → 生成本 MANIFEST。

### 11.3 平台备注（MSYS 环境坑，供后续 R* 基线复用）

1. **`sha256sum` 会吞 read-loop 的 stdin**：在 `while read` 循环体内调用 `sha256sum` 需用 `mapfile` 预载或 `<&3` 专用 fd（本基线脚本统一用 `3<`）。
2. **bash 5.3.20（MSYS）对 `$(( x + $(cmd "arg") ))` 解析异常**（把 `$(cmd)` 字面量留在表达式里）：先 `v=$(cmd)` 再 `$((x+v))`。
3. **WinuxCmd `diff` 1.2.1 有缺陷**：即使文件相同也打印 `diff diff -r ...` 头行；对部分大文件 `-u` hunk 会错位——**本基线改用 `git diff --no-index` 生成补丁**。
4. **WinuxCmd `patch` 1.2.1 有 CRLF 缺陷**（新文件/混合行尾），权威回放用 WSL GNU patch 2.8 或 `git apply`（§6.4）。
5. **路径含中文**（`docs/整合`）：脚本 UTF-8 直传；`git diff --no-index` 的 `a/` `b/` 前缀可直接 `-p1`。

### 11.4 验收对照（doc19 §11.2 + doc17 §6.5/§9.1）

| 条目 | 要求 | 本基线 | 结论 |
|---|---|---|---|
| 写范围 | 仅 artifacts/（R3_after/**、patches/**、ci/t02w_post_t06 接收残留） | ✅ 未写源码/CMake/build/docs；R0b/R0/ci 既有证据未覆盖 | ✅ |
| R3 全量快照 | 227 文件（R0b 包含范围 + 新文件） | 227 文件（§1.3 口径） | ✅ |
| MANIFEST | 时间/文件数/每文件 SHA256+字节/guard/恢复命令/已知漂移 | §1/§3/§5/§7/§8 | ✅ |
| SHA256SUMS | 227 OK | 227 OK / 0 FAILED | ✅ |
| 恢复 dry-run | 复制临时目录 + sha256sum -c 全 OK + diff 归因 0 非预期 | §2.3 | ✅ |
| patches/ | R0b_to_R3 + b9 + t17f + t02w，可反向应用 | §6（16 段；GNU patch/git apply 双向逐字节 PASS；链 3/3） | ✅ |
| 根目录清洁 | 无 test_logreplication.log | 已移入 residue 并登记（§8.4） | ✅ |
| 5 项偏差 | 登记 | §8.2（1–4 待追认 + 5 已闭环） | ✅ |
| R4a_before | 登记为 R3_after | §9.1（含 T05T 增量叠加要求） | ✅ |
| 回滚点 | 删除新增目录即可，不影响工作区 | 删 `R3_after_20261127/` + `patches/` | ✅ |

---

基线创建方式：13 目录 `find`（排除 docs/18、19）→ 逐文件捕获 SHA256/字节/mtime → `cp -p` 保 mtime 复制 →
副本一致性 + 抓取窗口 0 漂移 → `sha256sum -c`（227 OK）→ 临时目录恢复 dry-run（227 OK、差异全部归因）→
guard/third_party 对账 → `R0b_to_R3.full.patch`（16 段）+ b9/t17f/t02w 收回 → git apply/GNU patch 双向重放 → 本 MANIFEST。

本 MANIFEST 由 `baseline-keeper` 于 2026-11-27 15:44:12 +0800 生成；**恢复前不要删除或修改本目录**（已有 R* 目录只读）。

---

*（附）收尾复验：`sha256sum -c SHA256SUMS` → 227 OK / 0 FAILED（另见 `_meta/final_verify.log`）。*
