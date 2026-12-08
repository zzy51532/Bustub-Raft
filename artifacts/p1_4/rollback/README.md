# P1-4 回滚点（改动前原始文件）

来源：`%TEMP%\p1_ci_backup\`（任务开始时备份；仓库副本便于随 artifacts 保留）。
sha256 见同目录 `sha256.txt`。

| 仓库路径 | 回滚来源 |
|---|---|
| `scripts/linux/ci.sh` | `scripts/ci.sh` |
| `scripts/linux/format_check.sh` | `scripts/format_check.sh` |
| `test/recovery/chunked_snapshot_test.cpp` | `tests/chunked_snapshot_test.cpp` |
| `test/recovery/cluster_faults_test.cpp` | `tests/cluster_faults_test.cpp` |

回滚命令（在仓库根执行；只回退脚本与测试，保留 artifacts）：

```bash
cp artifacts/p1_4/rollback/scripts/ci.sh scripts/linux/ci.sh
cp artifacts/p1_4/rollback/scripts/format_check.sh scripts/linux/format_check.sh
cp artifacts/p1_4/rollback/tests/chunked_snapshot_test.cpp test/recovery/chunked_snapshot_test.cpp
cp artifacts/p1_4/rollback/tests/cluster_faults_test.cpp test/recovery/cluster_faults_test.cpp
rm -f scripts/linux/install_clang_format.sh scripts/linux/format_baseline.txt
```

新增文件（无对应原始版本）：`scripts/linux/install_clang_format.sh`、`scripts/linux/format_baseline.txt`。
