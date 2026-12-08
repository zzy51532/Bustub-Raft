# P2-5b 回滚点清单（2026-12-02）

> 仓库无 `.git`（`git rev-parse` = not a git repository），回滚完全依赖本目录副本。
> 冻结时刻：2026-12-02 09:35–09:41（Asia/Shanghai）；ci.sh 冻结哈希见 `FILELIST.tsv`。

## 1. 用途

P2-5b = format 增量治理（49c / P2-0 REPORT §7.2 遗留的 P1-4 时代既有 format 红）。
本批次对 **10 个文件** 执行固定 `clang-format 19.1.5` 纯格式化，并定向更新
`format_baseline.txt` 10 行 + `disk_format.sha256` 2 条（wal_log.h/.cpp 属 disk 25）。
**唯一可回滚文件面 = 下表 13 个文件**；无新增逻辑、无签名/常量/测试断言改动。

## 2. 冻结文件（13）

| # | 文件 | 说明 |
|---|---|---|
| 1–10 | `src/include/bustub_replica/{archive_coordinator,replica_app,replica_archive_service,replica_builder,replica_readiness}.h`、`src/include/replication/{filesystem_retry,snapshot_archiver,wal_archive,wal_log}.h`、`src/replication/wal_log.cpp` | 10 个被纯格式化的源文件 |
| 11 | `scripts/linux/format_baseline.txt` | format ratchet 基线（定向 10 行） |
| 12 | `scripts/linux/ci.sh` | CI 脚本（本批只作回滚冻结，**未修改**；冻结时 sha256 = `7a69d363…`，与 P2-3 S0 并发改动后的当前值一致） |
| 13 | `artifacts/ci/p5_s1_baseline/disk_format.sha256` | disk 25 冻结基线（定向 2 条哈希 + 4 行说明） |

完整路径/字节数/sha256 见 `FILELIST.tsv` 与 `SHA256SUMS`。

## 3. 回滚

```bash
# 只预演（校验备份完整性 + 打印当前/备份 sha）
bash artifacts/rollback/P2_5b_20261202/_meta/rollback.sh

# 执行回滚（还原 13 文件并复核 sha256）
bash artifacts/rollback/P2_5b_20261202/_meta/rollback.sh --yes
```

回滚后需复跑：`bash scripts/linux/format_check.sh`（会回到 10 红）、
`bash scripts/linux/verify_dir1.sh --static-only`、`bash scripts/linux/verify_phase6.sh --static-only`。

## 4. 目录结构

```
artifacts/rollback/P2_5b_20261202/
├── MANIFEST.md                  # 本文件
├── REPORT.md                    # 完成报告（含 diff/门禁/证据索引）
├── FILELIST.tsv                 # 13 文件：路径/字节数/sha256
├── SHA256SUMS                   # 13 文件 sha256（sha256sum -c 可校验）
├── files/                       # 13 个文件的改前副本（镜像仓库相对路径）
└── _meta/
    ├── setup_backup.sh          # 初次冻结（4 授权文件 + baseline + ci.sh）
    ├── extend_backup.sh         # 扩展冻结（+6 既有红 + disk_format）
    ├── format_10.sh             # clang-format -i ×2（幂等）+ --files 校验 + diff 落盘
    ├── verify_after_format.sh   # 纯格式 token 证明 + code_shape 预检 + 锚点检查
    ├── update_format_baseline_10.py  # format 基线定向 10 行（--check/--apply）
    ├── rebaseline_disk_format.py     # disk 25 定向 2 条（--check/--apply）
    ├── run_gates_after.sh       # format/dir1/phase6/docs/layers/shape 复跑
    ├── run_ci_quick.sh          # ci.sh --quick 验收（第一次尝试）
    ├── run_ci_quick2.sh         # 归档修复后的 ci.sh --quick 重试脚本
    ├── final_verify.sh          # 终验：quick + 3 目标构建 + CLI 冒烟 + 单测日志归档
    ├── diag_build.sh / diag_other_reds.sh / stat_ctimes.sh  # 只读诊断（归档损坏 / 6 红文件）
    ├── check_pure_format.py     # 复用 P2-0 纯格式自证实现（token 流等价口径）
    ├── rollback.sh              # 一键回滚
    ├── format_baseline.before.txt    # format 基线改前副本
    ├── disk_format.sha256.before     # disk 基线改前副本
    └── evidence/                # 全部日志/哈希/diff/证明
```
