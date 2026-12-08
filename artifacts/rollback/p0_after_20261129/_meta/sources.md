# `p0_after_20261129` 分组来源（provenance）

本文件解释 `GROUPS.tsv` 里每个分组的文件清单**从哪份证据得出**，便于逐条回溯。

## A. `A_dir1_c0_66`（66 文件）

- 直接读取 [`artifacts/rollback/dir1_c0_20261128/FILELIST.tsv`](../../dir1_c0_20261128/FILELIST.tsv)
  的 66 行路径（去掉 `files/` 前缀），逐个从**当前工作区**取内容。
- 这保证 after 基线与 before 基线是**同一批路径**，使 `same/changed/missing` 对账有确定意义。
- before 基线说明见 [`dir1_c0_20261128/MANIFEST.md`](../../dir1_c0_20261128/MANIFEST.md)。

## B1. `B_P0-1/P0-3`（7 文件）

来源：[`artifacts/p0_1_p0_3/REPORT.md`](../../../p0_1_p0_3/REPORT.md) §6 改动文件清单：

```text
src/include/replication/wal_log.h            P0-1：测试探针 + RemoveSegmentFile
src/replication/wal_log.cpp                  P0-1：删段失败重试/上报/FENCE 上游可见
test/recovery/wal_log_test.cpp               P0-1：+5 个用例
test/recovery/install_atomicity_test.cpp     P0-3：真实重启语义（作用域析构）
test/replica/wal_timeline_test.cpp           P0-3：平台分隔符
test/replica/object_store_test.cpp           P0-3：2 例 Windows 平台断言
test/support/faulty_fs.h                     P0-3：Windows _commit 可写句柄
```

## B2. `B_P0-2`（17 文件）

来源：[`artifacts/p0_2_timeline/p0_2_changes.patch`](../../../p0_2_timeline/p0_2_changes.patch)
的全部 17 个 `--- a/` / `+++ b/` 段（该 patch 即 P0-2 的改动面）。文件清单见主 MANIFEST §2.2。

## B3. `B_P0-5`（15 文件）

来源：[`docs/整合/38_P0-5完成报告.md`](../../../../docs/整合/38_P0-5完成报告.md) §7 变更清单：

- 新增 6：`src/include/replication/readiness.h`、`src/replication/readiness.cpp`、
  `src/include/bustub_replica/replica_readiness.h`、`src/bustub_replica/replica_readiness.cpp`、
  `test/recovery/recovery_e2e_test.cpp`、`scripts/linux/verify_dir1.sh`；
- 修改 9：`src/include/replication/raft_node.h`、`src/replication/raft_node.cpp`、
  `src/include/replication/tcp_transport.h`、`src/bustub_replica/replica_builder.cpp`、
  `tools/replicationd/replicationd.cpp`、`src/replication/CMakeLists.txt`、
  `src/bustub_replica/CMakeLists.txt`、`test/replica/replica_app_test.cpp`、`scripts/linux/ci.sh`。

（doc38 另记录了 `docs/整合/37`、`00_总纲` 的文档回填，属文档面；其中 37 在 D 组收录，
`00_总纲` 不在本基线范围。）

## B4. `B_P0-6`（2 文件）

来源：[`artifacts/p0_6/SUMMARY.md`](../../../p0_6/SUMMARY.md)：只改了两个脚本
`scripts/linux/verify_pitr.sh`（新增，真实 3 节点 e2e）、`scripts/linux/verify_backup.sh`
（追加"启动前 HST1 留档 + 逐字节断言"）。

## C. `C_scripts`（17 文件）

P0 门禁/恢复路径的可执行面：`ci.sh`（CI 接线）、`verify_dir1.sh`（方向一静态门禁）、
`verify_phase6.sh`/`verify_phase5.sh`/`verify_p4.sh`/`verify_p5.sh`（既有阶段门禁）、
`verify_backup.sh`/`verify_pitr.sh`（备份/PITR e2e）、`check_layers.sh`（分层）、
`format_check.sh`、`lint_docs.sh` + `scripts/lint_docs.py`、PITR 工具链
（`pitr_restore.sh`/`pitr_test.py`/`pitr_cli_e2e.py`/`pitr_truncate_wal.py`）、`run_tests.sh`。

## D. `D_docs`（7 文件）

恢复语义与 P0 口径来源：`docs/整合/32_系统SLO与一致性契约.md`、`33_方向一正确性硬化方案.md`、
`34_崩溃矩阵与恢复语义.md`、`35_方向一正确性硬化完成报告.md`、`36_系统总体结构.md`、
`37_未完成项优先级与执行计划.md`、`38_P0-5完成报告.md`。
不含 `docs/整合/39`（本基线自身的完成报告，不是被快照的代码面）。

## 与 P0 整体改动数的口径

- **P0-2 = 17 文件**（任务文字里的 "P0 改动 17 文件" 指这一子项）；
- **P0 整体并集 = 40 文件**：7（P0-1/P0-3）+ 17（P0-2）+ 15（P0-5）+ 2（P0-6）- 1（`replica_builder.cpp`
  被 P0-2/P0-5 共同修改）。
- 本基线收录 40 个 P0 文件（B 组，去重后），并额外收录方向一 66 文件、CI/verify 脚本、依据文档。
