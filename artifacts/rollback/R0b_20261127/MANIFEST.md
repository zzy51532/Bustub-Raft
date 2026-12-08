# R0b 回滚基线 MANIFEST — R0b_20261127

> **文档编号**：R0b（对应 `docs/整合/17_Phase4后续执行计划.md` **T01**）。
> **上游依据**：doc17 §0.1 / §2-P0-T01 / §9.1；doc16 §1.3、§9.2–§9.5；doc13 §5.4（R0）；doc14 §8-B8。
> **一句话**：本目录是 **2026-11-27 00:48 工作区状态** 的完整只读文件快照（226 个文件），作为 S4/S5 拆分前的 P0 回滚门禁；
> 旧基线 `R0_20261127`（11 文件，00:21）**已过期**，不得再作为 S4 回滚点（doc16 §9.5）。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `R0b_20261127` |
| 创建时间 | 快照开始 `2026-11-27 08:52:46 +0800`；哈希完成 `2026-11-27 08:53:25 +0800`；校验完成 `2026-11-27 08:55:45 +0800`；本 MANIFEST 生成 `2026-11-27 09:04:36 +0800`（Asia/Shanghai，CST +0800） |
| 创建者 | `baseline-keeper`（T01；写范围仅 `artifacts/rollback/R0b_20261127/**`） |
| 仓库根目录 | Windows `C:\Users\Administrator\Desktop\bustub-master`；Git Bash `/c/Users/Administrator/Desktop/bustub-master`；WSL `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 基线目录 | `artifacts/rollback/R0b_20261127/` |
| 覆盖范围 | **13 个目录的递归副本**（T01 写集闭包的超集，逐目录见 §1.2、与 T01 逐文件清单的差异见 §10.4） |
| distinct 文件数 | **226**（`files/` 内 source 文件；T01 要求 ≥100 ✅） |
| 总字节数 | 2384238（约 2.27 MiB） |
| 校验结果 | `sha256sum -c SHA256SUMS` → **226 OK / 0 FAILED**；恢复 dry-run → **226 OK / 0 FAILED，13/13 目录 `diff -r` 无差异** |
| 与 R0 的关系 | R0 的 11 个文件全部包含在本基线中：其中 **7 个逐字节未变**、**4 个为 00:47–00:48 收口后版本**（§6.1/§6.2）；另补齐 doc16 §9.2–§9.4 的 **25 个代码/测试文件 + 4 篇文档**（§6.3） |
| 状态 | ✅ **可作为 S4/S5 及 T04–T17 的 before 回滚点**；R0 仅作审计参照 |

### 1.1 目录内容（哪些用于恢复，哪些只是证据）

| 路径 | 性质 | 说明 |
|---|---|---|
| `files/` | **恢复用** | 226 个源文件，镜像仓库相对路径（如 `files/src/replication/tcp_transport.cpp`）；恢复时只复制本目录 |
| `MANIFEST.md` | 证据 | 本文：基线信息、文件清单/SHA256、guard 哈希、R0 差异、交叉校验、恢复命令 |
| `SHA256SUMS` | 证据 / 机器校验 | 226 行 GNU `sha256sum` 格式，路径前缀 `files/`，供 `sha256sum -c` 直接使用 |
| `FILELIST.tsv` | 证据 | 226 行原始数据：相对路径、字节数、mtime、SHA256 |
| `DRYRUN.log` | 证据 | 恢复 dry-run 的命令与结果记录 |
| `_meta/` | 证据 | 生成器脚本、guard 哈希、R0/doc16 对账、漂移检查、最终复验日志（**不参与恢复**） |

### 1.2 覆盖的 13 个目录

| # | 源目录（仓库相对路径） | 文件数 | 字节数 | 覆盖内容 |
|---|---|---|---|---|
| 1 | `src/include/replication/` | 36 | 137064 | 复制层头文件：TCP 传输 / Raft 节点与状态 / 快照 / WAL / RPC / 端口抽象 |
| 2 | `src/replication/` | 20 | 276269 | 复制层实现：tcp_transport.cpp / raft_node.cpp / snapshot_* / wal_* 等 + CMakeLists |
| 3 | `src/bustub_replica/` | 5 | 65456 | SQL 复制服务与存储引擎适配：sql_replica_service / bus_tub_storage_engine / sql_command |
| 4 | `src/include/bustub_replica/` | 6 | 14636 | SQL 复制服务头文件：Port、StorageEngine、SqlReplicaService、SqlStateMachine |
| 5 | `tools/` | 47 | 300760 | 全部工具源码与 CMakeLists：bustub-replica / bustub-sql-client / raftctl / replicationd / replication-demo 等 |
| 6 | `test/replica/` | 7 | 62122 | Phase 4 P0 回归、Raft 节点/状态、SQL 命令/状态机、端口测试（7 个 cpp） |
| 7 | `test/recovery/` | 34 | 276126 | 快照 / 恢复 / PITR / 故障注入 / durability / crash matrix 等（34 个文件） |
| 8 | `src/catalog/` | 5 | 20866 | catalog / schema / column / table_generator |
| 9 | `src/storage/table/` | 4 | 18164 | table heap / table iterator / tuple |
| 10 | `src/storage/index/` | 6 | 44524 | B+Tree index / hash index / index iterator |
| 11 | `src/concurrency/` | 5 | 48826 | lock manager / transaction manager / watermark |
| 12 | `scripts/linux/` | 33 | 100476 | Linux 构建、CI、备份/恢复、诊断、lint 文档、labs 等脚本 |
| 13 | `docs/整合/` | 18 | 1018949 | 00–17 整合文档（含 doc16 修改清单与 doc17 执行计划等决策依据） |
| — | **合计** | **226** | **2384238** | 与 `files/` 实测一致（`find files -type f` / `FILELIST.tsv`） |

### 1.3 约束与状态

- **只读快照**：创建过程未修改任何源码、`CMakeLists.txt`、`scripts/`、`test/`、`docs/`；**未写入 `build/`、`build_support/` 或 WSL `build-linux/`**（Windows 侧没有 `build-linux`）。
- **无 git**：仓库不是 git 仓库（`git status` → not a git repository），按要求未执行 `git init`；回滚完全依赖本目录副本 + SHA256 + 本 MANIFEST（doc14 B8 / doc13 §5.4 约定）。
- **不含构建产物与第三方源码**：`build/`、`third_party/` 不在快照内；`third_party/` 只记录树摘要（§5.2）作为"不得变化"的 guard。
- **`files/` 之外的证据文件不参与恢复**：恢复只使用 `files/`；`_meta/`、`SHA256SUMS` 等供审计与校验。
- **artifacts 约定例外**：`artifacts/README.md` 约定 artifacts 不放源码；本目录是按任务要求建立的回滚基线，属显式例外，清理演示产物时勿删除本目录。
- **本基线不生成 patch**：R0b 是 before 基线；按 §9.1 约定，后续任务结束后生成 `R<n>_after` + `patches/`。

---

## 2. 校验（验收命令与实测结果）

### 2.1 基线完整性（所有副本逐字节自校验）

```bash
cd artifacts/rollback/R0b_20261127
sha256sum -c SHA256SUMS
# 实测（2026-11-27 08:55:45 +0800 与生成后复验 2026-11-27 09:04:35 +0800）：226 行 OK，0 行 FAILED
```

原始输出：`_meta/verify_self.log`（步骤 B）与 `_meta/final_verify.log`（生成后复验）。

### 2.2 恢复后对工作区校验（在仓库根目录执行）

```bash
cd <repo-root>
sed 's#  files/#  #' artifacts/rollback/R0b_20261127/SHA256SUMS | sha256sum -c
# 期望：226 行全部 OK
```

### 2.3 恢复 dry-run（T01 第 4 步，已完成）

| 步骤 | 命令 | 结果 |
|---|---|---|
| ① 复制到临时目录 | `cp -a artifacts/rollback/R0b_20261127/files/. <tmp>/` | 成功 |
| ② 临时树校验 | `cd <tmp> && sed 's#  files/#  #' ../SHA256SUMS \| sha256sum -c` | **226 OK / 0 FAILED** |
| ③ 与原目录对比 | `diff -r <tmp>/<dir> <repo-root>/<dir>`（13 个目录） | **13/13 目录 0 差异**（rc=0） |

> 平台说明：本机 `diff` 是 WinuxCmd 1.2.1（MSYS `usr/bin/diff.exe`，非 GNU diff），对每个被比较文件都会打印一行
> `diff diff -r ...` 头行（即使内容相同）。因此原始日志 `_meta/dryrun_diff.raw.log` 有 226 行头行，
> 但**真实差异行（hunk / "Only in" / rc≠0）为 0 行**（`_meta/dryrun_diff.log` 为空）。文件集与内容一致性另有 §7 的
> 226/226 SHA256 对账与 0 drift 结果作为更强证据。

### 2.4 T01 验收数字对照

| T01 验收项 | 要求 | 实测 | 结论 |
|---|---|---|---|
| MANIFEST 全量 `sha256sum -c` | 全部 OK | 226/226 OK，0 FAILED | ✅ |
| distinct 文件数 | ≥ 100 | 226 | ✅ |
| 覆盖 doc16 §9.2–§9.4 缺口 | 25 个代码/测试 + 4 篇文档 | 29/29（§6.3/§7） | ✅ |
| 恢复 dry-run | 通过 | 临时目录复制 + 226 OK + diff 无差异 | ✅ |
| 不修改非 `artifacts/` 文件 | 是 | guard 18 个 CMakeLists + third_party 摘要复制前后一致（§5/§7） | ✅ |

---

## 3. 文件清单与 SHA256（226 个）

- 下表路径 = 仓库相对路径 = `files/` 内相对路径；SHA256 为副本实测值（与源文件捕获时逐字节一致，§7）。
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
| 56 | `src/bustub_replica/sql_state_machine.cpp` | 31754 | `38c0fb56f190ad99db4606b6bd140927ed7ebe0771fe6b6576f70f5219a5b111` |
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
| 69 | `src/include/bustub_replica/sql_replica_service.h` | 2371 | `0039fb2df5056b08223c508607e81914801051ade7b876748ca162868548b4ab` |
| 70 | `src/include/bustub_replica/sql_state_machine.h` | 4905 | `c67b29423ecb82e3ce9e497acd7bacbb084209574d4b5572d269e6e5e6fd388f` |
| 71 | `src/include/bustub_replica/sql_state_machine_port.h` | 1361 | `cbcbe3706a5e7583f5cd908e5f8f3fbc85c46aa25d15cd7425cd260c91120897` |
| 72 | `src/include/bustub_replica/storage_engine.h` | 2227 | `2e37c59d63bbbb5300a8bba185a87728ca1a423cf95823186a2076e4b75a8249` |
| 73 | `src/include/replication/byte_order.h` | 2085 | `14aa167a6a56fbdbacc558a054ca7d57832aba2e5fcafe92cca9fba6fdc170e6` |
| 74 | `src/include/replication/client_transport.h` | 1280 | `74d3f6fdbbeac942c294a6610c8515391904ee395811490aaec11ee4f39c858d` |
| 75 | `src/include/replication/config.h` | 1772 | `c25ffc1a168b404eb2eb24cfdf3f969d915b227d0802e9573d6bebac28f096e6` |
| 76 | `src/include/replication/crc32.h` | 1074 | `20d69ff12987e42684d08a9187e2a138b2c33d966503408a52845a6273b25409` |
| 77 | `src/include/replication/fault_injection.h` | 3278 | `683e971a14e8511b08a35ab3ab9d7a915fd1df9f6e3af6400beb30112319a130` |
| 78 | `src/include/replication/faulty_raft_transport.h` | 3576 | `94d7a7df82968b5474fdee93ac298ec7c4fb91a073f68b197792c575dd54a1ec` |
| 79 | `src/include/replication/file_util.h` | 2258 | `fa3d6f33eaa164a2e94ecc9e92a4c3bd97d992844ee78248dce987998e25b941` |
| 80 | `src/include/replication/hard_state.h` | 1844 | `d62cd088b47ab2612ff596ef21c4db1290e571da9a00ea15f65cbf17645be7d9` |
| 81 | `src/include/replication/http_server.h` | 1726 | `fea74beafecfde7831c82160e3d6f99112030fb9116ee07b884515355310c6ab` |
| 82 | `src/include/replication/in_memory_raft_transport.h` | 2946 | `4cf674c3a0f800e1e3a66bf90c35f3e02f64218823a368b0d8386a5028929d60` |
| 83 | `src/include/replication/linearizability.h` | 4279 | `e3c0cc10c1c70067e27fd1d016ddb0fde45d143a53133997ba5880aedf5112f0` |
| 84 | `src/include/replication/log.h` | 2132 | `5070ec24124a3282d43ff30de54c90cd82147b55975bcf2cd236979a149c98f4` |
| 85 | `src/include/replication/log_store.h` | 4282 | `1f173c267ccc1431130b6cd37d536a4e8c72b6cf7ede8ead41158dc4499df150` |
| 86 | `src/include/replication/metrics.h` | 3033 | `afced4952aabc74f0e638354a0a092e6d683cd5973f73c04f80e1befbf6084d5` |
| 87 | `src/include/replication/raft_messages.h` | 2423 | `dc3d2a301641c8b503558dc3bb7982c8b6d74af92404aaab622d0dfc4bbc1ab1` |
| 88 | `src/include/replication/raft_node.h` | 7383 | `fa87a9a24487e837eecf28c973ad50f3505821daabb6183976a6cba0e80a90ac` |
| 89 | `src/include/replication/raft_state.h` | 2950 | `54f61c16afc447e34ec0c3d89e1e69e94d4212a52e6454d4e0a33ca0048e68f0` |
| 90 | `src/include/replication/raft_transport.h` | 1959 | `e7144daf47f71e6c40ff99a47f5aea2cd267824b83c05b9a26a79bc1a3de112c` |
| 91 | `src/include/replication/raft_types.h` | 1146 | `cf746923c9626d3568406b256f12e8af91297a82a83adeccda04c81356c299d2` |
| 92 | `src/include/replication/replicated_wal.h` | 12905 | `39f21b43a2154774acc374f5b5a139d8dd7e8cc5a1e307e60628b3ead9204d75` |
| 93 | `src/include/replication/rpc_metrics.h` | 1810 | `0d99c0c78b979c7f4aba408cd50da2f51edfe129fc6cb1c0ee6166f207f134d6` |
| 94 | `src/include/replication/snapshot_file.h` | 1634 | `aec219f17c5f68a9cbaa2b2c582397ef68e70a633ebf68b3662e8dff707233a0` |
| 95 | `src/include/replication/snapshot_service.h` | 4136 | `69b7ddc09cc72e401bfa4910681a006648a869c6bb93ae7f89c11d4933098517` |
| 96 | `src/include/replication/snapshot_store.h` | 3917 | `d8edcf6e4e0db92980fd63727b437d8033f3ab33c2c7724d4b3bc02c5f38479d` |
| 97 | `src/include/replication/startup.h` | 1510 | `99323f11028744ed72ad3d7af7e7c8044d94351728f3b903bb8260aa52dd23bf` |
| 98 | `src/include/replication/state_machine.h` | 9301 | `272297a0fa664a584d868f8729cc2c6d8ba0a30e0cf856e1adf5da01f721d999` |
| 99 | `src/include/replication/state_machine_host.h` | 1442 | `33c0b463ed4af7a6ee6a33e511d442f5a0c27f68b9a42cb47866dca39fa9b8b1` |
| 100 | `src/include/replication/tcp_client_transport.h` | 1671 | `0a6a4558be47cbc303872f5bf03396242a4044dfa8635b2196580c07d56a525e` |
| 101 | `src/include/replication/tcp_transport.h` | 29339 | `3c7922105b7e74ba6569090e1b8027423d9e4b31e9e0c27a8a6e35ae7eaf40c4` |
| 102 | `src/include/replication/version.h` | 797 | `4ac2c7502230c39b7bb6303ae2bad0b4fe2864d32a6a9b3592c7369a2042997d` |
| 103 | `src/include/replication/wal_entry.h` | 798 | `42e2cdeb44fd5312999f576290b1d6bbb75114fa3733cb1b47d0b04ebdbdca1e` |
| 104 | `src/include/replication/wal_file.h` | 3504 | `64daf0e1b810a9d64cdd73813c5757b7b4a3c784fb08512c3e6d90230534670e` |
| 105 | `src/include/replication/wal_log.h` | 4725 | `d44fe357225d3e905d020fe49baa80778c30d5e7cade2a0c027c765d95bf9135` |
| 106 | `src/include/replication/wal_record.h` | 2221 | `b9c63bd0c455b950fadd78a5b8854204a26be557a40461a64c4bb192deddce2a` |
| 107 | `src/include/replication/wal_storage.h` | 2185 | `4963c0371b59ac9c3bbff8bc2f3799d630ca8dfe73a546d7000a78dc4e0d7490` |
| 108 | `src/include/replication/wal_writer.h` | 3743 | `4abf9338a5379c22acec8a21c27d7565893ab256bdb81b71fa0f0884eb454f47` |
| 109 | `src/replication/CMakeLists.txt` | 474 | `61d73da7c7cb4e46ac10404d4b0371a0be6a39ae85c910c6917b52d54e03a79d` |
| 110 | `src/replication/config.cpp` | 3520 | `e9d4dd2722e422112ae9757dcb913097472c1b795bb116d6f75e644b9e331504` |
| 111 | `src/replication/fault_injection.cpp` | 2371 | `69b31467baeff0ff5f30c19e787cf831046e5e61ebc332d5d3e859625fe75e8d` |
| 112 | `src/replication/file_util.cpp` | 3594 | `7f64fd55d7ff30183ae658c7316ce10b2d91f52e0aadaddcba37fc24713baeeb` |
| 113 | `src/replication/hard_state.cpp` | 2463 | `0b2533b461cb1a7bebecf5a4c3fa41f58b1b9215a954ca7b16ee267a2e46beff` |
| 114 | `src/replication/http_server.cpp` | 5615 | `794ec1fed8106c2ffddfce539a42a4d1d39932e1db5354ec23ee0cd8d9929412` |
| 115 | `src/replication/log.cpp` | 4905 | `969b841ef97a536c77445683c5c720679a044cfb3234cfc8f4a23b82ff14d72f` |
| 116 | `src/replication/metrics.cpp` | 4243 | `6c1ce8593472a6954a932b7277038944108588b92c211af91631f00ed92d39f6` |
| 117 | `src/replication/raft_node.cpp` | 4848 | `7945c25447001c0bfed01941e0c6c4910243f73078835ddaec485f7e019f44d6` |
| 118 | `src/replication/replicated_wal.cpp` | 37181 | `aecfee68f9f8fb4f07e47b630d4f1b80bf2e53dc26f7b57d99b69b2d8be63ca9` |
| 119 | `src/replication/snapshot_file.cpp` | 5195 | `90f646d88ba18debaff35bad74154ef6d8f044cf204374563aa2f47ceece1d33` |
| 120 | `src/replication/snapshot_service.cpp` | 13636 | `d87b827ba16f97f696607cfc29f4e5030ec9e05fb7c473c2adf131c1a8cb5791` |
| 121 | `src/replication/snapshot_store.cpp` | 15505 | `7f1dfc741b0b0fff1e51d494ed9281520df46597951ae7f7c0bbfc90f73ea4ec` |
| 122 | `src/replication/startup.cpp` | 5303 | `546b4d44806e466b276cc53ddb899f30e5c0661f30b25de443b47e4f8f785d52` |
| 123 | `src/replication/state_machine_host.cpp` | 1811 | `22eae658f0891f68d7049dcc019d5240fea06f4c46d6332e723b456a7651c818` |
| 124 | `src/replication/tcp_transport.cpp` | 129544 | `9f664909bf18412d027642cf35c41ae4cc5e0fad6deb693e40adf9c0d5bdb6bb` |
| 125 | `src/replication/wal_file.cpp` | 6410 | `82e867533d20446377693d29871029054a5dfefd66b5acda6b0cb5803cca3b9a` |
| 126 | `src/replication/wal_log.cpp` | 19966 | `3350c2da570051c1da15b9d1ddb97145dae55a995eadb0040a047f0c7b106ce9` |
| 127 | `src/replication/wal_record.cpp` | 2654 | `fc63ff4136ee394b2d4644c9cdc97012109f0e6f6ac811111cca1ea6ea54e90c` |
| 128 | `src/replication/wal_writer.cpp` | 7031 | `178411548a9b5ca09d5e2f4351381f234d2a2f19e5fdf68c3599d112ee591778` |
| 129 | `src/storage/index/CMakeLists.txt` | 296 | `214df372677d2b722760fa80be08daa678296470ebc452317e72a25a1497c3bf` |
| 130 | `src/storage/index/b_plus_tree.cpp` | 33256 | `0d7bddedff529c8a1570e0c15cab37badd38304fdaf01ca94c567fdc747cc27b` |
| 131 | `src/storage/index/b_plus_tree_index.cpp` | 3151 | `25ceb2c7464fe23d60f75334ee7bc4a882847590f3b2849317f31eee21c64803` |
| 132 | `src/storage/index/extendible_hash_table_index.cpp` | 2393 | `4c8a1a1062731d2cc8477020eadd2f760162ebf3d38db76d670b6eb0338f08a0` |
| 133 | `src/storage/index/index_iterator.cpp` | 2983 | `301faa7124710ba72cd00b9108d9a4d71b7612931c4bc3b4c0924c26c87e527c` |
| 134 | `src/storage/index/linear_probe_hash_table_index.cpp` | 2445 | `7d2d6b34e11947f34b3619acc50a859569173f74e065b8aa2146d2eff1a78186` |
| 135 | `src/storage/table/CMakeLists.txt` | 209 | `132a73cb2d978d80743f6fc8c974047ef2a00913536d92ba2441ffd3d2f8ce47` |
| 136 | `src/storage/table/table_heap.cpp` | 10899 | `ca6a8054bfc0c54603597f35aa54c93abfff1caef1f396752be0525108295e84` |
| 137 | `src/storage/table/table_iterator.cpp` | 2426 | `e3479d1b47cd16ba20a0faa4faf052e27c9b5d7b687e02cbe052125d2b24ccc3` |
| 138 | `src/storage/table/tuple.cpp` | 4630 | `087311ae3b9e6583f11e75d548f3869e9ce39f40722f877aa1df31eb234073ba` |
| 139 | `test/recovery/append_batch_test.cpp` | 6220 | `e195c6a38e44c617c441b67c85b0bdb5b3daf161419526bc775c1b8e0d9e20b8` |
| 140 | `test/recovery/auth_test.cpp` | 2583 | `f6568737654759fee0b0231e8c6df173069494979a52ca698c9c94fcfd64a6c0` |
| 141 | `test/recovery/chunked_snapshot_test.cpp` | 15230 | `23e0b9c43342839c9a101ece925e9068caf53c202f56b4443ce987e529be47a3` |
| 142 | `test/recovery/cluster_faults_test.cpp` | 7173 | `61dbbb68db8d7ef3dd38d3c206f0881ecc328b12138350c7c8090712edcc7d30` |
| 143 | `test/recovery/compaction_test.cpp` | 8206 | `110991042d00209d90921e106c71afff5cb764f2ad7137e5a60ff4cd014388ac` |
| 144 | `test/recovery/crash_matrix_test.cpp` | 5141 | `6db261743e58c318429405ab83ed78bb8fec406e38fdcedfcf7e5ab5df9aa975` |
| 145 | `test/recovery/dst_sim.h` | 21926 | `b3e35add6d373199f95391a158ac29724dd6b7640707cf6ef140f00293f33fda` |
| 146 | `test/recovery/dst_test.cpp` | 10231 | `fce8e5caf1808965fdd8a925baa06bddc69c0d618d020324963ba9cd7a9a0670` |
| 147 | `test/recovery/durability_test.cpp` | 10647 | `d1e2df538566a0f5f088cdd9d134ae4ca4006005454710777bcd79a0d8cfbc23` |
| 148 | `test/recovery/election_test.cpp` | 4786 | `0cb10be0731a8b4a23d79b5d3b73f80a3e8185035b05dee47b07450b4032638d` |
| 149 | `test/recovery/fault_injection_test.cpp` | 8100 | `169640ff48461923783bb63bf0615f2c99e8e90dbbb71646c3b5026ca66a07a3` |
| 150 | `test/recovery/fault_rpc_test.cpp` | 3932 | `9aa28c35afd7540be4655a895838b985e1471f62254a7268b07ba6b6999dd6a1` |
| 151 | `test/recovery/file_util_test.cpp` | 3010 | `86098f2dec7d512e04af164323cde73a28e9e878f268c51c010e677e27ecd8b1` |
| 152 | `test/recovery/idempotency_test.cpp` | 2087 | `848cb88ef3e31c7a130f92758cb7a012842f3e55306d57cd2df18909829ad162` |
| 153 | `test/recovery/linearizability_test.cpp` | 3386 | `93f3c21da63e9d4651bc4ddcb36f1569a07e65aacf0fd1e91c7e4ad64882d85e` |
| 154 | `test/recovery/log_recovery_test.cpp` | 5069 | `267d4cc29cc17d76e3d723ca50f39a797cc2fe01b096abc76e15c82ce9d3e171` |
| 155 | `test/recovery/log_replication_test.cpp` | 18116 | `646412d0ac8cd795279c2dfd691301a9b078551685f31b03f1564c0dad5add8d` |
| 156 | `test/recovery/log_store_test.cpp` | 2300 | `ab33ece230e379868142f0a34e906d2e442d1c341e80fc3e5e158738f62f96bd` |
| 157 | `test/recovery/log_test.cpp` | 3666 | `ac5064aac06f9b308de9b771393aaa218f1e664592aa3542e6a09faa00942beb` |
| 158 | `test/recovery/metrics_test.cpp` | 9719 | `dc37178dbcca1b8165e05625a628cc10d6b9f2f79509b105b1dd4a028509da36` |
| 159 | `test/recovery/multi_node_test.cpp` | 12155 | `db090f8821d23e8fcee2b9e645c97e82ae62efba3c88c58dfc45a6fc03a82579` |
| 160 | `test/recovery/partition_test.cpp` | 5058 | `870af1c0f9aafcf7e1137fedd521c7a96079d0c05aaf728d51eaf682a722756f` |
| 161 | `test/recovery/prevote_test.cpp` | 8784 | `8a7c76a693fa797d071320e860dc8a63e78b2b715d2d0ee37d0148898970a799` |
| 162 | `test/recovery/recovery_test.cpp.disabled` | 10684 | `0d9febf06d7591237c3b190ba047f3c13b8dddb0004d2d939cfea8d466894c29` |
| 163 | `test/recovery/replication_concurrency_test.cpp` | 4432 | `e8b8dba12a284b92a89502b80bc4a05e05f53cbad47a44d4441cad580edafced` |
| 164 | `test/recovery/replication_protocol_test.cpp` | 16069 | `52e29b553b6265c4b111deb7be034a939a0f347a960782102e16cf73eea56bd8` |
| 165 | `test/recovery/snapshot_state_test.cpp` | 14568 | `2fcd40ac2041dea95d387108633b40209f709a531006c53b8927d782c5c5f130` |
| 166 | `test/recovery/snapshot_test.cpp` | 4931 | `d57b8c04deb7cd2b4654067c8e9264923d20bb10aa8a7c3647a69def74012d8f` |
| 167 | `test/recovery/startup_test.cpp` | 3244 | `37a17e1fe71694b0fdeda87febc8a630abc6062b3f89bf4132fd304760ee75c4` |
| 168 | `test/recovery/symmetric_raft_test.cpp` | 7687 | `2103be53ad39e555c1eaa4d8c114e5b560e635206961b1c4ba9a6fb6e585207c` |
| 169 | `test/recovery/tcp_robustness_test.cpp` | 4276 | `a243ecf59d050f714b23ce558ff8dfe50f0129d0edf017c6dde90c0448472ba9` |
| 170 | `test/recovery/wal_file_test.cpp` | 10559 | `31cd3cdea89ccf68c5fd325b0e4293aea85fd5394eadbc729255d9f84da81c93` |
| 171 | `test/recovery/wal_log_test.cpp` | 19402 | `5f345964d84606188f26a408b23c1f2ba87f07f21a5a67ca1a22a1ed6208fcc4` |
| 172 | `test/recovery/wal_record_test.cpp` | 2749 | `dabeae1cf56d59cab2da481e07fdb3aed1a0b89ac441836402b1bba14bb600c5` |
| 173 | `test/replica/raft_node_test.cpp` | 13679 | `cdc1df4eb726873657d6061c5d2d14953748a89cbe1eccdb3df111d57a14441b` |
| 174 | `test/replica/raft_p0_regression_test.cpp` | 18811 | `f9d41bef80d2f4e44774e7ac1db25ef133bb539c919c8b33a99a9c548e5915b6` |
| 175 | `test/replica/raft_state_test.cpp` | 5108 | `24fac2ca53b49d3d8a843af31ee4c236f4bf9ba7056585c03475ffbe0d81791e` |
| 176 | `test/replica/sql_command_test.cpp` | 2628 | `bc47c59759c4009c9703eae3e493d8dbfb38b4e8e9b0f3e956efc035bdddb3e5` |
| 177 | `test/replica/sql_replica_service_test.cpp` | 2799 | `f3ff808705882cab167010abd3dd7c1b97fb8c6289adcf4945c45568d27adefb` |
| 178 | `test/replica/sql_state_machine_test.cpp` | 16437 | `6546138bcd9d5b892f43f1324240e951517ef1fe259e93881b06800017cbdd96` |
| 179 | `test/replica/transport_port_test.cpp` | 2660 | `a921d6afc2ee2d939fcd0b47837b71b5f009683b70af04c56b2af42974a83c7f` |
| 180 | `tools/CMakeLists.txt` | 949 | `daaf78e8c800aaf9409ce1f671d6315024ba127a75678de905fc952c06302c6c` |
| 181 | `tools/b_plus_tree_printer/CMakeLists.txt` | 261 | `b32a1ea87fdc6862eed2cea47b249bf2cf085a121e78f0c56fe0414ecf5af4e1` |
| 182 | `tools/b_plus_tree_printer/b_plus_tree_printer.cpp` | 4188 | `2b335ae71ab087bbd02c97d4707eedd5c18f6e6c20e256eee53b3e272a792de3` |
| 183 | `tools/backtrace.cpp` | 781 | `62c8a20c44afb221285f734546e2aa27e18fcc5ef7d820d13abbd43480f7c55d` |
| 184 | `tools/bpm_bench/CMakeLists.txt` | 266 | `c7cf4ca354a1ea4faac2dc694312f659faf7cf3eff0cbd78648951c94a4c2c93` |
| 185 | `tools/bpm_bench/bpm_bench.cpp` | 9279 | `7fb93a3b3ab72f784b517e9be3c33c8f7d03349f07d75cc23138b141f607d844` |
| 186 | `tools/btree_bench/CMakeLists.txt` | 212 | `fad48454c37ef78c65b67d4367e1f6866a47f66518fdef67fc71264d29473828` |
| 187 | `tools/btree_bench/btree_bench.cpp` | 8701 | `1e39950937b4d980b09916e036443b863f613734dfeeab0403bdf1e3d6e3836d` |
| 188 | `tools/bustub-replica/CMakeLists.txt` | 133 | `0b2731c88fa57d8c5997bf41f7851aa1591065f8c287c0504c67914f8946ada9` |
| 189 | `tools/bustub-replica/main.cpp` | 14403 | `f9ae524fc4dff81b3216dff51165a2efeff4ea914da34f16c823e9fea3634b93` |
| 190 | `tools/bustub-sql-client/CMakeLists.txt` | 137 | `a41c0559ea3abaaa309a25c64b5a492bc228522a2fb9a64d9ba5bd44c416f37e` |
| 191 | `tools/bustub-sql-client/main.cpp` | 10619 | `471ad99c622322ce08493bd0280fa2e52746be01ed2dcb7f06f391ca90e107ed` |
| 192 | `tools/check-annotations.ps1` | 5195 | `6db93640e135ac81ec9dcbe149e7a8991badb521b0370131b361911791dc300c` |
| 193 | `tools/htable_bench/CMakeLists.txt` | 219 | `a4b00291d62cc2d58fd38aea48e2d6f38634daddf60c735f94f6b73f896e88f9` |
| 194 | `tools/htable_bench/htable_bench.cpp` | 8955 | `b039a7b3488bdda6d2ed29c1585e634539b1a11dffae49dc5509e96c65bcf731` |
| 195 | `tools/lincheck/CMakeLists.txt` | 119 | `79946e5a57ba573769286ffd1bf9a7a6bb07db728180cb75f6a29b90da5bcc55` |
| 196 | `tools/lincheck/lincheck.cpp` | 3658 | `b7fda19b616f4db150f6a01c4732e9705f9952199a82b03e4075c77269abfd19` |
| 197 | `tools/merge-annotations.ps1` | 10083 | `64c46bce6f8ba862f7dcebd6ec882ced1afe2da8fde135c67b12b931b9288a9c` |
| 198 | `tools/nc-shell/CMakeLists.txt` | 209 | `ee7f31cd0431d965ac19b2ae775dda62f6ffa70d8bd458f7c58e676fa1389006` |
| 199 | `tools/nc-shell/nc-shell.cpp` | 7846 | `4bf5390f96a935f6a87ba28cd4177f8c825abc356c6b5b56e92634631627f172` |
| 200 | `tools/pending-corrections.md` | 9596 | `1413a917108b989663abfbfda02ba8e70a690e5bd041ca6e093919d547ef6c89` |
| 201 | `tools/raft-cluster-demo/CMakeLists.txt` | 104 | `9f0588ff9ea68f660321d1ecc1921f3163cc71bfcb879030f8d2e1abb2911184` |
| 202 | `tools/raft-cluster-demo/raft-cluster-demo.cpp` | 9000 | `98dffab637c763e87943d1cefa5c9cc8d8b15aded2f5267bc4ed6aa563f393db` |
| 203 | `tools/raftctl/CMakeLists.txt` | 114 | `4fa76d3e7b48a2911ec68b3a481995d314ef473ec0419e816dae9a9c5a3f972e` |
| 204 | `tools/raftctl/raftctl.cpp` | 12203 | `e037a969ca26c979ba2ac7ae909b2def6f38bf58855a92e1cba9aace9791729a` |
| 205 | `tools/repair-ch9.ps1` | 4497 | `077f3bf4996cb44e30a12a565f1ba68a78688be289a5ff9723dde97200548f83` |
| 206 | `tools/replication-demo/CMakeLists.txt` | 159 | `a9d2da32e6a8ffae49a610cee39b8356e028580568d446f037258a3cb5cea952` |
| 207 | `tools/replication-demo/replication-demo.cpp` | 13789 | `6d85ee9c1a6b03a00ad4dd1faf68df0c07cad1e38bd846cf8940d1588a5331e1` |
| 208 | `tools/replicationd/CMakeLists.txt` | 139 | `aeef1bc3ab2e441821dc640eddca6469eff11c0022baddba2c808e99bd6a52b7` |
| 209 | `tools/replicationd/replicationd.cpp` | 22568 | `8ce6f6e895224b962f0f7df69f2a1b6534dfc37454620d8911a67feaca6d1112` |
| 210 | `tools/shell/CMakeLists.txt` | 517 | `41952d0c018cb7a68ce0b03512918fb1a5e758e811faca67e8af2d2e230bf9ff` |
| 211 | `tools/shell/shell.cpp` | 4343 | `c478b86a2d8a4ade45b37289a522eea2443a7cc221a19ce3a36616442ad78093` |
| 212 | `tools/showcase/index.html` | 14284 | `77696333ad899231e65891ef8c7fca96abe424e4ad160e1784d8c35b5b66dcd8` |
| 213 | `tools/showcase/showcase.py` | 49438 | `53144331bb122ae9d4a911a3ff1af66926538be372d689b49de6c292c4fe4f74` |
| 214 | `tools/sqllogictest/CMakeLists.txt` | 230 | `1e4ae3b7c165f30117f730bd94c7992b5b0da336f9c1e88c4c2114ceddea5553` |
| 215 | `tools/sqllogictest/parser.cpp` | 5540 | `a350443d474bbf15f0e6e6d3502bac5fde0e38c0436dd76b949fe8900855e7cf` |
| 216 | `tools/sqllogictest/parser.h` | 6254 | `573e8655859ca3a62d3cc73ed68b0a3174cc7f677814549d5e9239b4b53f1e51` |
| 217 | `tools/sqllogictest/sqllogictest.cpp` | 16097 | `976c2785f5b94f6b7a928f1045a7bb99461d53394a91fffbb12ad579d6ad352e` |
| 218 | `tools/terrier_bench/CMakeLists.txt` | 221 | `76479c95b5c259ebca6a26cc6b3b5d6cf07c059f18faa26714e2b05d00f903e4` |
| 219 | `tools/terrier_bench/terrier.cpp` | 24894 | `846abf8d69a852a047abf328080c4055dbd77312bf250136d7ef1ecbd8525f1b` |
| 220 | `tools/wasm-bpt-printer/CMakeLists.txt` | 472 | `3449cf6424b9e8884a505b8e3bf9a3191cb565a15663f3a4b4e72867d7fd2212` |
| 221 | `tools/wasm-bpt-printer/extra_files/index.html` | 7734 | `96c8a0ccd28f82dfe5860311eda4d9fdf8c97a685665456f56146ba567419835` |
| 222 | `tools/wasm-bpt-printer/wasm-bpt-printer.cpp` | 3408 | `9fb37a06d0e952e4b4f79f4ea351ac7a395efb74023b59d440a13f48b8ab47dd` |
| 223 | `tools/wasm-shell/CMakeLists.txt` | 436 | `319912efd0243e2f4e3ac23d341c07f75031883df99afebf264d507bf42b6e25` |
| 224 | `tools/wasm-shell/extra_files/index.html` | 6492 | `fcfe8cfd368dc7215480c47d9f781f2a8bef5bea1ebc49b4ec48a2ac2faf0a91` |
| 225 | `tools/wasm-shell/extra_files/vercel.json` | 186 | `fe8afe63fe80521df852c0667c1b7bb3c4425a18f79c4d809a23d466f4e89706` |
| 226 | `tools/wasm-shell/wasm-shell.cpp` | 1832 | `2fe81ef7de175aa846b07d6f6bd517007f19d183d2f0e35be28442a473842e78` |

合计 **226** 个文件 / **2384238** 字节。

---

## 4. 关键文件状态（00:47–00:48 未审计改动的捕获证据）

### 4.1 行数 / 字节 / SHA256 / mtime

| 文件 | 行数 | 字节 | SHA256 | mtime |
|---|---|---|---|---|
| `src/include/replication/tcp_transport.h` | 687 | 29339 | `3c7922105b7e74ba6569090e1b8027423d9e4b31e9e0c27a8a6e35ae7eaf40c4` | 2026-11-27 00:47:49.402980100 +0800 |
| `src/replication/tcp_transport.cpp` | 3460 | 129544 | `9f664909bf18412d027642cf35c41ae4cc5e0fad6deb693e40adf9c0d5bdb6bb` | 2026-11-27 00:47:40.853905700 +0800 |
| `src/include/replication/snapshot_service.h` | 110 | 4136 | `69b7ddc09cc72e401bfa4910681a006648a869c6bb93ae7f89c11d4933098517` | 2026-11-27 00:47:55.987772400 +0800 |
| `src/replication/snapshot_service.cpp` | 354 | 13636 | `d87b827ba16f97f696607cfc29f4e5030ec9e05fb7c473c2adf131c1a8cb5791` | 2026-11-27 00:48:01.332008600 +0800 |
| `src/include/replication/raft_node.h` | 165 | 7383 | `fa87a9a24487e837eecf28c973ad50f3505821daabb6183976a6cba0e80a90ac` | 2026-11-26 22:39:10.458827700 +0800 |
| `src/replication/raft_node.cpp` | 119 | 4848 | `7945c25447001c0bfed01941e0c6c4910243f73078835ddaec485f7e019f44d6` | 2026-11-26 22:39:20.908764300 +0800 |
| `src/include/replication/raft_state.h` | 78 | 2950 | `54f61c16afc447e34ec0c3d89e1e69e94d4212a52e6454d4e0a33ca0048e68f0` | 2026-11-26 22:28:34.739980500 +0800 |
| `src/include/replication/raft_messages.h` | 93 | 2423 | `dc3d2a301641c8b503558dc3bb7982c8b6d74af92404aaab622d0dfc4bbc1ab1` | 2026-11-26 22:10:17.511555300 +0800 |
| `src/include/replication/state_machine_host.h` | 44 | 1442 | `33c0b463ed4af7a6ee6a33e511d442f5a0c27f68b9a42cb47866dca39fa9b8b1` | 2026-11-26 16:18:48.636680400 +0800 |
| `src/replication/state_machine_host.cpp` | 60 | 1811 | `22eae658f0891f68d7049dcc019d5240fea06f4c46d6332e723b456a7651c818` | 2026-11-26 16:18:54.161566600 +0800 |
| `test/replica/raft_p0_regression_test.cpp` | 422 | 18811 | `f9d41bef80d2f4e44774e7ac1db25ef133bb539c919c8b33a99a9c548e5915b6` | 2026-11-26 23:40:18.159648000 +0800 |
| `scripts/linux/ci.sh` | 210 | 9257 | `0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051` | 2026-11-26 23:56:03.264042900 +0800 |
| `docs/整合/16_Phase1-4修改文件清单.md` | 486 | 52593 | `b6b6676181bd1a7664c0b5f22c0853274a4b3c967856cd4adb4805778cbef243` | 2026-11-27 08:33:34.941640700 +0800 |
| `docs/整合/17_Phase4后续执行计划.md` | 843 | 98419 | `743545961ee88c23f6be207cdb0afd6f6426eeee40c4650799ece7ff5561b0f9` | 2026-11-27 08:38:58.829675100 +0800 |

### 4.2 与 doc17 §0.1「当前基线事实」的数值对账

| 对象 | doc17 记录 | R0b 实测 | 结论 |
|---|---|---|---|
| `src/replication/tcp_transport.cpp` | 3460 行 / 129544 B，mtime 00:47:40 | 3460 行 / 129544 B，mtime 00:47:40 | ✅ 一致 |
| `src/include/replication/tcp_transport.h` | 687 行 / 29339 B，mtime 00:47:49 | 687 行 / 29339 B，mtime 00:47:49 | ✅ 一致 |
| `src/replication/snapshot_service.cpp` | 354 行 / 13636 B，mtime 00:48:01 | 354 行 / 13636 B，mtime 00:48:01 | ✅ 一致 |

### 4.3 测试/CI 计数（与 doc16 §11.1 对账）

| 项 | doc16 §11.1 | R0b 实测 | 结论 |
|---|---|---|---|
| `test/replica` | 7 文件 / 66 用例 | 7 个 `.cpp` | ✅（用例数不重算） |
| `test/recovery` | 34 文件（32 cpp + 1 头 + 1 disabled） | 34 个文件 | ✅ |
| `scripts/linux/ci.sh` TARGETS | 38（doc16 时点） | 38 个 `*_test` target | ✅ 与 R0 相同（T02 将补第 39 个 `log_recovery_test`，见 §9） |

---

## 5. guard 哈希（不复制、但基线窗口内必须保持不变）

按 T01 要求，下列对象**不在快照内**（不能/不应复制），因此记录 SHA256 作为 guard：任何后续任务若改动它们，
必须在对应 R* 基线登记理由；本基线窗口内的二次校验结果见 §5.3。

### 5.1 `CMakeLists.txt`：根 + 各未快照子目录（本表 18 个）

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

> 说明：`src/replication/CMakeLists.txt`、`src/bustub_replica/CMakeLists.txt`、`src/catalog/CMakeLists.txt`、
> `src/storage/{table,index}/CMakeLists.txt`、`src/concurrency/CMakeLists.txt` 与 `tools/**/CMakeLists.txt`（共 24 个）
> 已随所属目录复制进 `files/`，其 SHA256 见 §3，不再重复列为 guard。根 `CMakeLists.txt`、`src/CMakeLists.txt`、
> `test/CMakeLists.txt` 及各未复制子目录的 `CMakeLists.txt` 共 18 个在本表中。

### 5.2 `third_party/` 树摘要（不得变化）

```text
文件数: 766
摘要命令: find third_party -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum
摘要值:   31831bf03e7b13fc03f24af1f42b2e037f035d96a30edcbb4b02e3efd61d930e
```

### 5.3 二次校验（复制前 vs 完成后）

| 对象 | 复制前 | 完成后 | 结论 |
|---|---|---|---|
| 18 个 `CMakeLists.txt` | 见 `_meta/guard_before.tsv` | 见 `_meta/guard_after.tsv` | 逐字节一致 ✅ |
| `third_party/` 树摘要 | `31831bf03e7b13fc03f24af1f42b2e037f035d96a30edcbb4b02e3efd61d930e` | `31831bf03e7b13fc03f24af1f42b2e037f035d96a30edcbb4b02e3efd61d930e` | 一致 ✅ |
| 226 个源文件（捕获值 vs 完成时工作区） | — | 226 SAME / 0 DRIFT | 无漂移 ✅ |

---

## 6. 与 R0 的差异（为什么 R0 不能直接用于 S4 回滚）

**结论先行**：R0（`R0_20261127`，00:21 建，11 文件）早于 00:47–00:48 的 4 文件收口补丁，且未覆盖 doc16 §9.2–§9.4
的 25 个代码/测试文件与 4 篇文档。R0b 把工作区补成**完整回滚点**：R0 的 11 个文件全在 R0b 内，问题文件是收口后版本。

### 6.1 R0 的 7 个"逐字节未变"文件（交叉验证通过）

| # | 文件 | R0 SHA256 | R0b SHA256 | 状态 |
|---|---|---|---|---|
| 1 | `src/include/replication/raft_node.h` | `fa87a9a24487e837eecf28c973ad50f3505821daabb6183976a6cba0e80a90ac` | `fa87a9a24487e837eecf28c973ad50f3505821daabb6183976a6cba0e80a90ac` | 逐字节未变 ✅ |
| 2 | `src/include/replication/raft_state.h` | `54f61c16afc447e34ec0c3d89e1e69e94d4212a52e6454d4e0a33ca0048e68f0` | `54f61c16afc447e34ec0c3d89e1e69e94d4212a52e6454d4e0a33ca0048e68f0` | 逐字节未变 ✅ |
| 3 | `src/include/replication/state_machine_host.h` | `33c0b463ed4af7a6ee6a33e511d442f5a0c27f68b9a42cb47866dca39fa9b8b1` | `33c0b463ed4af7a6ee6a33e511d442f5a0c27f68b9a42cb47866dca39fa9b8b1` | 逐字节未变 ✅ |
| 4 | `src/replication/raft_node.cpp` | `7945c25447001c0bfed01941e0c6c4910243f73078835ddaec485f7e019f44d6` | `7945c25447001c0bfed01941e0c6c4910243f73078835ddaec485f7e019f44d6` | 逐字节未变 ✅ |
| 5 | `src/replication/state_machine_host.cpp` | `22eae658f0891f68d7049dcc019d5240fea06f4c46d6332e723b456a7651c818` | `22eae658f0891f68d7049dcc019d5240fea06f4c46d6332e723b456a7651c818` | 逐字节未变 ✅ |
| 6 | `src/replication/CMakeLists.txt` | `61d73da7c7cb4e46ac10404d4b0371a0be6a39ae85c910c6917b52d54e03a79d` | `61d73da7c7cb4e46ac10404d4b0371a0be6a39ae85c910c6917b52d54e03a79d` | 逐字节未变 ✅ |
| 7 | `scripts/linux/ci.sh` | `0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051` | `0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051` | 逐字节未变 ✅ |

### 6.2 R0 之后变化的 4 个文件（doc16 §1.3 对账）

| # | 文件 | R0 SHA256 | R0b（当前）SHA256 | 变化原因（doc16 §1.3 / doc17 §0.2） | doc16 期望 SHA 一致 |
|---|---|---|---|---|---|
| 1 | `src/include/replication/tcp_transport.h` | `a9f5256a84206f70c3cf317820aa85a217a3164c73e0bac75742afedddeae15c` | `3c7922105b7e74ba6569090e1b8027423d9e4b31e9e0c27a8a6e35ae7eaf40c4` | 新增 `std::mutex apply_mutex_`；补 `apply_latch_`/`apply_mutex_`/`last_applied_` 锁序契约注释与 R-SNAP-01 契约注释（R-INV-08、R-SNAP-01、B6） | YES ✅ |
| 2 | `src/replication/tcp_transport.cpp` | `3b89d2597e7e2f8839a46bd107099aaa3a9ac2810ab491a73ccdcaac40bd1c53` | `9f664909bf18412d027642cf35c41ae4cc5e0fad6deb693e40adf9c0d5bdb6bb` | ① `install_base` 中 4 个索引改 `std::max` 单调前进；② `ApplyCommitted()` 加 `apply_mutex_` 串行；③ `InstallSnapshotChunk()` 加 `apply_latch_`；④ `SetMetrics()` 锁外注册（R-SNAP-01、R-INV-08、LK15-01） | YES ✅ |
| 3 | `src/include/replication/snapshot_service.h` | `ae132f3edb8478245377c0473012a1f6f51e180ebf8a53d87885905362a6b98b` | `69b7ddc09cc72e401bfa4910681a006648a869c6bb93ae7f89c11d4933098517` | `InstallChunk()` 加"调用方须持 `apply_latch_`、不得反向取 `snapshot_stage_latch_`"契约注释（**纯注释**，R-SNAP-01） | YES ✅ |
| 4 | `src/replication/snapshot_service.cpp` | `20bb925e626e28794e7e4da17070b58937cfe1b0516639705f3c4155730e2572` | `d87b827ba16f97f696607cfc29f4e5030ec9e05fb7c473c2adf131c1a8cb5791` | `InstallChunk()` 内两段 R-SNAP-01 临界区注释（SaveFromFile→RestoreFromFile→install_base→SetPosition 同一临界区；**纯注释**） | YES ✅ |

### 6.3 R0 未覆盖、R0b 已补齐的 29 个文件（doc16 §9.2–§9.4）

#### 6.3.1 代码/测试新增文件 17 个（doc16 §9.2）

| # | 文件 | Phase | R0 有副本 | R0b 有副本 | 字节 |
|---|---|---|---|---|---|
| 1 | `src/include/bustub_replica/sql_replica_service.h` | P1 | ❌ 无 | ✅ 有 | 2371 |
| 2 | `src/bustub_replica/sql_replica_service.cpp` | P1 | ❌ 无 | ✅ 有 | 13322 |
| 3 | `src/include/bustub_replica/sql_state_machine_port.h` | P1 | ❌ 无 | ✅ 有 | 1361 |
| 4 | `test/replica/sql_replica_service_test.cpp` | P1 | ❌ 无 | ✅ 有 | 2799 |
| 5 | `src/include/bustub_replica/storage_engine.h` | P2 | ❌ 无 | ✅ 有 | 2227 |
| 6 | `src/include/bustub_replica/bus_tub_storage_engine.h` | P2 | ❌ 无 | ✅ 有 | 2197 |
| 7 | `src/bustub_replica/bus_tub_storage_engine.cpp` | P2 | ❌ 无 | ✅ 有 | 13785 |
| 8 | `src/include/replication/raft_transport.h` | P3 | ❌ 无 | ✅ 有 | 1959 |
| 9 | `src/include/replication/client_transport.h` | P3 | ❌ 无 | ✅ 有 | 1280 |
| 10 | `src/include/replication/tcp_client_transport.h` | P3 | ❌ 无 | ✅ 有 | 1671 |
| 11 | `src/include/replication/rpc_metrics.h` | P3 | ❌ 无 | ✅ 有 | 1810 |
| 12 | `src/include/replication/faulty_raft_transport.h` | P3 | ❌ 无 | ✅ 有 | 3576 |
| 13 | `src/include/replication/in_memory_raft_transport.h` | P3 | ❌ 无 | ✅ 有 | 2946 |
| 14 | `test/replica/transport_port_test.cpp` | P3 | ❌ 无 | ✅ 有 | 2660 |
| 15 | `src/include/replication/raft_messages.h` | P4 | ❌ 无 | ✅ 有 | 2423 |
| 16 | `test/replica/raft_node_test.cpp` | P4 | ❌ 无 | ✅ 有 | 13679 |
| 17 | `test/replica/raft_p0_regression_test.cpp` | P4 | ❌ 无 | ✅ 有 | 18811 |

#### 6.3.2 文档新增文件 4 篇（doc16 §9.3）

| # | 文件 | R0 有副本 | R0b 有副本 | 字节 |
|---|---|---|---|---|
| 1 | `docs/整合/12_RaftNode拆分方案.md` | ❌ 无 | ✅ 有 | 69957 |
| 2 | `docs/整合/13_RaftNode风险审查.md` | ❌ 无 | ✅ 有 | 70195 |
| 3 | `docs/整合/14_Phase4已完模块审核.md` | ❌ 无 | ✅ 有 | 58728 |
| 4 | `docs/整合/15_Raft锁序与线程契约.md` | ❌ 无 | ✅ 有 | 90334 |

#### 6.3.3 被修改但 R0 未覆盖的文件 8 个（doc16 §9.4）

| # | 文件 | R0 有副本 | R0b 有副本 | 字节 |
|---|---|---|---|---|
| 1 | `src/bustub_replica/CMakeLists.txt` | ❌ 无 | ✅ 有 | 240 |
| 2 | `tools/bustub-replica/main.cpp` | ❌ 无 | ✅ 有 | 14403 |
| 3 | `tools/bustub-sql-client/main.cpp` | ❌ 无 | ✅ 有 | 10619 |
| 4 | `tools/raftctl/raftctl.cpp` | ❌ 无 | ✅ 有 | 12203 |
| 5 | `src/include/bustub_replica/sql_state_machine.h` | ❌ 无 | ✅ 有 | 4905 |
| 6 | `src/bustub_replica/sql_state_machine.cpp` | ❌ 无 | ✅ 有 | 31754 |
| 7 | `src/include/replication/replicated_wal.h` | ❌ 无 | ✅ 有 | 12905 |
| 8 | `src/replication/replicated_wal.cpp` | ❌ 无 | ✅ 有 | 37181 |

> 注：§6.3.1（17）+ §6.3.3（8）共 25 个代码/测试文件即 doc16 §9.2/§9.4 的"回滚缺口"；§6.3.2 的 4 篇文档
> 是 Phase 4 决策依据（doc16 §9.3 建议与 R0 一起归档）。以上 29 个文件在 `files/` 内均存在且已计入 §3/SHA256SUMS。

### 6.4 使用结论

- **R0b 可用于全量回滚**：`cp -a artifacts/rollback/R0b_20261127/files/. .` 即可把上述 13 个目录恢复到 00:48 状态。
- **不要用 R0 覆盖 R0b 的 4 个文件**：R0 恢复会重新引入 `SetMetrics` ABBA、`InstallChunk` 无 `apply_latch_`、
  `install_base` 回退、无 `apply_mutex_` 四个问题（doc16 §9.5）。
- R0 目录 `artifacts/rollback/R0_20261127/` **保持只读**，不得修改（§9.1 约定）。

---

## 7. 交叉校验记录（全部实测，可复现）

| # | 校验项 | 方法 | 实测结果 | 结论 |
|---|---|---|---|---|
| 1 | 基线自校验 | `sha256sum -c SHA256SUMS`（226 行） | OK=226，FAILED=0 | ✅ |
| 2 | 恢复树校验 | 临时目录 + 去前缀 `sha256sum -c` | OK=226，FAILED=0 | ✅ |
| 3 | 恢复后与工作区一致 | `diff -r` × 13 目录 | 13/13 无差异（真实 hunk 0）+ 226/226 SHA 相同 | ✅ |
| 4 | R0 未变 7 文件 | SHA256 对比 R0 MANIFEST | 7/7 SAME | ✅ |
| 5 | R0 变化 4 文件 | SHA256 对比 doc16 §1.3 | 4/4 变化且与 doc16 期望值一致（doc16_match=4/4） | ✅ |
| 6 | doc16 缺口覆盖 | 29 文件存在性 + SHA 记录 | 9.2=17/17、9.3=4/4、9.4=8/8，合计 29/29 | ✅ |
| 7 | 工作区漂移 | 捕获后重算 226 文件 SHA256 | 226 SAME / 0 DRIFT | ✅ 无漂移 |
| 8 | guard（构建清单） | 复制前后字段对比 | 18/18 行逐字节一致 | ✅ |
| 9 | third_party 树 | 树摘要前后对比 | `31831bf03e7b13fc03f24af1f42b2e037f035d96a30edcbb4b02e3efd61d930e` 前后一致 | ✅ |

原始数据：`_meta/r0_cross.tsv`（第 4/5 项）、`_meta/coverage.tsv`（第 6 项）、`_meta/drift.tsv`（第 7 项）、
`_meta/guard_before.tsv`/`guard_after.tsv`（第 8 项）、`_meta/verify_self.log`/`final_verify.log`（第 1/2 项）。

---

## 8. 恢复命令

> 恢复只使用 `files/`。`_meta/`、`SHA256SUMS`、`FILELIST.tsv`、`DRYRUN.log` 是证据，不参与恢复。
> 恢复后建议立即跑 §8.3 校验；再按 §8.4/§8.5 同步 WSL 并重建。

### 8.1 全量恢复（推荐）

PowerShell（在仓库根目录；PowerShell 接受 `/` 作为路径分隔符）：

```powershell
cd C:/Users/Administrator/Desktop/bustub-master
Copy-Item -Path ./artifacts/rollback/R0b_20261127/files/* -Destination . -Recurse -Force
```

Git Bash / WSL bash（等价写法）：

```bash
cd /c/Users/Administrator/Desktop/bustub-master     # WSL 下用 /mnt/c/Users/Administrator/Desktop/bustub-master
cp -a artifacts/rollback/R0b_20261127/files/. .
```

### 8.2 恢复单个目录 / 单个文件

```bash
# 单个目录
cp -a artifacts/rollback/R0b_20261127/files/src/replication/. src/replication/
# 单个文件
cp -a artifacts/rollback/R0b_20261127/files/src/replication/tcp_transport.cpp src/replication/tcp_transport.cpp
```

### 8.3 恢复后校验（仓库根目录执行；期望 226 行 OK）

```bash
cd /c/Users/Administrator/Desktop/bustub-master
sed 's#  files/#  #' artifacts/rollback/R0b_20261127/SHA256SUMS | sha256sum -c
```

### 8.4 同步 WSL 并重建 `build-linux`

```powershell
powershell -ExecutionPolicy Bypass -File ./scripts/windows/sync_to_wsl.ps1
wsl -d Ubuntu -u administrator -- bash -lc "cd /home/administrator/bustub && cmake --build build-linux -j$(nproc)"
```

（基线不含构建目录；恢复源码后必须重建，否则 `build-linux/` 二进制仍定格在旧代码上。）

### 8.5 Windows 侧重建（如需要）

```powershell
cd C:/Users/Administrator/Desktop/bustub-master
cmake --build build -j 8
```

### 8.6 注意事项

- `cp`/`Copy-Item` **不会删除**基线之后新增的文件：若需严格回到基线状态，先手动移走基线后的新文件（本项目约定按需回滚，避免 `rm -rf src` 误删）。
- 恢复 `scripts/linux/ci.sh` 会回到 **38 target** 版本（见 §9）；若 T02 已加 `log_recovery_test`，需重新补该行。
- 恢复 `docs/整合/` 会回到本基线捕获时的 00–17 文档；基线之后新建的文档（如 T03 的 `18_*`）不会被删除。
- §5 的 guard 对象（根/各子目录 `CMakeLists.txt`、`third_party/`）不在快照内；若怀疑它们被改动，按 §5 的 SHA256 人工核对，通常无需恢复。

---

## 9. 并发任务差异登记（T01 ∥ T02）

- T01（本基线）与 T02（全量 CI 基线）按 doc17 §2 P0 约定可并行：T01 只写 `artifacts/rollback/`，T02 只写构建目录 + `scripts/linux/ci.sh` 的 `TARGETS` 一行 + `artifacts/ci/`。
- **捕获时** `scripts/linux/ci.sh`：SHA256 `0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051`，`TARGETS` 含 38 个 `*_test` target（与 R0 相同，尚缺 T02 计划补的 `log_recovery_test` → 预计 39）。
- **登记规则**：若 T02 在本基线之后修改 `ci.sh`，基线内仍是 38-target 版本。单独回滚 `ci.sh` 会丢失 T02 的 `log_recovery_test` target；T02 完成后的新哈希应在后续 `R*` 基线（R1 起）登记，不回写本 MANIFEST（§9.1：已有 R* 目录只读）。
- **捕获窗口漂移实测**：`2026-11-27 08:55:45 +0800` 对 226 个文件重算 SHA256 → **226 SAME / 0 DRIFT**（原始数据 `_meta/drift.tsv`）。即捕获窗口内无源码/文档/脚本并发写入。

---

## 10. 附录

### 10.1 生成方式（可复现）

- 环境：Windows Git Bash / MSYS `bash 5.3.20(1)-release`，`LANG=zh-CN`（UTF-8）。
- 生成器：`_meta/build_baseline.sh`（driver）调用 `_meta/_r0b_stepA_copy_hash.sh` → `_meta/_r0b_stepB_verify.sh` → `_meta/_r0b_stepC_manifest.sh`。
- 复现：`rm -rf artifacts/rollback/R0b_20261127 && bash artifacts/rollback/R0b_20261127/_meta/build_baseline.sh`（会重建本目录；仅写 `artifacts/`）。
- 关键动作：逐目录 `cp -a` → 逐文件 `sha256sum`/`stat` → guard 前后对比 → `sha256sum -c` → 临时目录恢复 dry-run → R0/doc16 对账 → 生成本 MANIFEST。

### 10.2 T01 验收对照

| T01 条目 | 要求 | 本基线 |
|---|---|---|
| 写范围 | 仅 `artifacts/rollback/R0b_20261127/**` | ✅ 未写源码/CMake/build |
| 动作 1：写集闭包复制 | replication 核心文件、bustub_replica、test/replica、test/recovery、tools、scripts/linux、docs/整合 | ✅ 13 个目录整目录复制（超集，见 §10.4） |
| 动作 2：MANIFEST | 时间、文件数、每文件 SHA256+字节、guard 哈希、恢复命令、与 R0 差异 | ✅ §1/§3/§5/§8/§6 |
| 动作 3：交叉校验 | R0 的 7 个未变文件一致；4 个变化文件与 doc16 §1.3 一致 | ✅ §6.1/§6.2/§7 |
| 动作 4：恢复 dry-run | 临时目录 + `sha256sum -c` 全 OK + 与原目录 `diff -r` 无差异 | ✅ §2.3 |
| 验收：distinct 文件数 | ≥ 100 | ✅ 226 |
| 验收：覆盖 doc16 §9.2–§9.4 | 17+8+4 = 29 | ✅ 29/29 |
| 回滚点 | 本任务不写源码，回滚 = `rm -rf artifacts/rollback/R0b_20261127` | ✅（删除基线不影响工作区） |

### 10.3 平台备注（MSYS 环境坑，供后续 R* 基线复用）

1. **`sha256sum` 会吞掉 read-loop 的 stdin**：在 `while read ... < <(find ...)` 循环体内调用 `sha256sum "$f"` 会让循环只跑第一条；本基线用 `mapfile -d ''` 预载路径数组规避（脚本内已加 `</dev/null`）。
2. **`bash 5.3.20`（MSYS）对 `$(( x + $(cmd "arg") ))` 解析异常**（会保留字面量）：先 `v=$(cmd "arg")` 再 `$((x + v))`。
3. **`diff` 是 WinuxCmd 1.2.1 而非 GNU diff**：即使文件相同也打印 `diff diff -r ...` 头行；判断差异看 hunk/「Only in」/rc（§2.3）。
4. **路径含中文**（`docs/整合`）：脚本 UTF-8 直传即可；不要用 `-print0 | xargs` 之外的非 UTF-8 管道过滤。

### 10.4 与 T01 逐文件清单的差异（本基线为超集）

- 任务要求**整目录**复制 13 个目录；doc17 T01 动作 1 列的是其中关键文件的**子集清单**。本基线按整目录递归复制，因此额外包含：
  `src/include/replication` 全部 36 个头文件（T01 点名 12 个）、`tools/` 全部 47 文件（T01 点名 4 个工具目录）、
  `scripts/linux/` 全部 33 文件（T01 点名 2 个）、`docs/整合/` 全部 18 篇（T01 点名 8 篇），
  以及 `src/catalog`(5)、`src/storage/table`(4)、`src/storage/index`(6)、`src/concurrency`(5) 全部源码。
- 这是**超集**，满足 T01 且不违反其约束；同时覆盖 T04–T17 可能触碰的脚本/工具/文档/目录（如 T02 的 `ci.sh`、T17 的 `snapshot_store.cpp`、S5 的 `src/concurrency` 上下文）。
- 若审计要求"只按 T01 子集"，可用 `FILELIST.tsv` 按路径过滤，不影响本基线的完整性。

### 10.5 文件证据索引（`_meta/`）

| 文件 | 内容 |
|---|---|
| `build_baseline.sh` / `_r0b_step{A,B,C}_*.sh` | 生成器（可复现） |
| `start_ts.txt` / `hash_done_ts.txt` | 时间戳 |
| `counts.env` / `counts2.env` | 计数与校验结果（机器可读） |
| `guard_before.tsv` / `guard_after.tsv` | 18 个 CMakeLists guard 前后值 |
| `third_party_before.txt` | third_party 树摘要 |
| `r0_cross.tsv` | R0 11 文件与 doc16 §1.3 对账 |
| `coverage.tsv` | doc16 §9.2–§9.4 覆盖对账（29 行） |
| `keyfacts.tsv` | 关键文件行数/字节/SHA/mtime（14 行） |
| `verify_self.log` / `final_verify.log` | `sha256sum -c` 原始输出（226 OK） |
| `dryrun_restored.log` / `dryrun_diff.raw.log` / `dryrun_diff.log` / `diff_tool_note.txt` | 恢复 dry-run 原始证据 |
| `drift.tsv` | 捕获窗口工作区漂移检查（仅表头 = 0 漂移） |
| `dir_counts.tsv` / `FILELIST.tsv`（上级目录） | 目录计数 / 全量文件原始数据 |

---

基线创建方式：逐目录 `cp -a` 复制到 `files/`（保留 mtime），逐文件 SHA256 与字节数记入 `SHA256SUMS`/`FILELIST.tsv`，
复制前后做 guard 对比，完成后做 `sha256sum -c` 与恢复 dry-run。本 MANIFEST 由 baseline-keeper 于 2026-11-27 09:04:36 +0800 生成；
**恢复前不要删除或修改本目录**（已有 R* 目录只读）。

---

*（附）MANIFEST 生成后最终复验：`sha256sum -c SHA256SUMS` → 226 OK / 0 FAILED（`_meta/final_verify.log`，2026-11-27 09:04:35 +0800）。*
