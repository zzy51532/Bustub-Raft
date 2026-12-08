# P4c 变更清单（MANIFEST）

> 生成：2026-11-28。P4c 只改测试 / CI 门禁 / 文档 / 证据；`src/**` 与 Windows `build/` 0 文件改动。

## 修改（10 个仓库文件）

| 文件 | 变更 |
|---|---|
| `test/replica/object_store_test.cpp` | +8 错误路径用例（LocalObjectStore 参数/形状/权限/发布/URI 解析） |
| `test/replica/snapshot_archiver_test.cpp` | +6 用例（缺依赖、本地/远端元数据损坏、List 过滤、Fetch 目标错误、POSIX 权限） |
| `test/replica/wal_archive_test.cpp` | +5 用例（33 种 manifest 损坏表驱动、段形状损坏、Copy/Fetch 错误、POSIX 权限） |
| `test/replica/wal_timeline_test.cpp` | +5 用例（非法路径、容错 JSON/时间钳制、报告上限、空查询、POSIX I/O 失败） |
| `test/replica/archive_coordinator_test.cpp` | +5 用例（选项夹紧、生命周期/入队、退避中停机、状态文件损坏/转义、扫描/持久化错误） |
| `test/replica/replica_archive_service_test.cpp` | +4 用例（null 输出/非法前缀、非法代名过滤、远端清单损坏、POSIX 目录错误） |
| `tools/bustub-pitr/pitr_test.cpp` | +2 用例（坏 ARCHIVE_META、被篡改 WAL manifest）→ 18/18 |
| `scripts/linux/ci.sh` | TARGETS 50→54；coverage 阶段 dual-extract + 门禁（replication ≥83.7%，新增文件 ≥80%）；PITR 阶段加 `bustub-pitr-test` |
| `scripts/linux/verify_phase6.sh` | A3 比较忽略 `[[deprecated]]` 属性（P4a 兼容；签名仍逐字比较），失败明细输出 |
| `artifacts/ci/p5_s1_baseline/disk_format.sha256` | 只重基线 4 个被 P2a 追加过 sidecar 的 WAL 文件哈希（旧值留档） |
| `docs/整合/31_Phase7_P4c_coverage.md` | 本任务文档（新增） |

## 新增证据（`artifacts/ci/p7_p4c/`）

`coverage_before_after.md`、`base50_analysis.txt`、`coverage_after_p7_tests_only.txt`、
`coverage_after_p4c.txt`、`coverage_final_analysis.txt`、`logs_base50/`、`logs_withp7/`、
`linux_full_ci.log`、`final_cov*.info`、`final_coverage_summary.txt`、`final_case_count.txt`、
`disk_format_rebaseline.md`、`frozen_header_diffs.txt`、`diff_public_api.py`、复现脚本若干。

## 未改动（硬约束）

- `src/**`：0 文件（wire / disk 25 / 61 API / 生产代码全部未动；`find src -newermt` = 0）。
- `build/`（Windows）：0 文件。
- `CMakeLists.txt` / 根 `CMakeLists.txt` / `test/CMakeLists.txt`：未动（测试由 glob 自动发现，无需改 CMake）。
- 没删任何源码/测试；没有 `lcov --exclude` / `LCOV_EXCL_*`。
