# 方向一 C0 证据包（`artifacts/ci/dir1_c0/`）

> **阶段**：方向一「正确性硬化」**C0 = 契约 + 只读基线**。
> **时间**：2026-11-28 23:34–23:58（Asia/Shanghai）。
> **性质**：**只读**阶段。未改任何源码 / 测试 / `CMakeLists.txt` / `scripts/` / `build*/`。
> **上游文档**：[`32_系统SLO与一致性契约.md`](../../../docs/整合/32_系统SLO与一致性契约.md)、
> [`33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md)、
> [`34_崩溃矩阵与恢复语义.md`](../../../docs/整合/34_崩溃矩阵与恢复语义.md)。

---

## 1. 交付物清单

| 交付物 | 位置 | 状态 |
|---|---|---|
| SLO 与一致性契约 | [`docs/整合/32_系统SLO与一致性契约.md`](../../../docs/整合/32_系统SLO与一致性契约.md) | ✅ 新增（SLO 22 条 + I1–I14 + 读一致性 + 故障模型） |
| 正确性硬化方案 | [`docs/整合/33_方向一正确性硬化方案.md`](../../../docs/整合/33_方向一正确性硬化方案.md) | ✅ 新增（W1–W7 / 文件级改动 / 测试计划 / C0–C8 / 验收 / 风险） |
| 崩溃矩阵与恢复语义 | [`docs/整合/34_崩溃矩阵与恢复语义.md`](../../../docs/整合/34_崩溃矩阵与恢复语义.md) | ✅ 新增（P/F/S/I/A 共 28 点 × 期望恢复状态 × 测试名） |
| 只读回滚基线 | [`artifacts/rollback/dir1_c0_20261128/`](../../rollback/dir1_c0_20261128/MANIFEST.md) | ✅ 66 文件；`SHA256SUMS` + `FILELIST.tsv` + `TREE.sha256` + `MAC.txt` + `MANIFEST.md` + `DRYRUN.log` |
| 本证据包 | `artifacts/ci/dir1_c0/` | ✅ 本文 + 4 份日志 |

## 2. 验收结果（全部实测）

| # | 命令 | 结果 | 日志 |
|---|---|---|---|
| 1 | `python3 scripts/lint_docs.py` | **PASS**：72 个文件，链接/围栏/符号引用通过（C0 前 69 + 3 篇新文档） | [`docs_lint.log`](docs_lint.log) |
| 2 | `python3 artifacts/rollback/dir1_c0_20261128/_meta/baseline.py verify` | **PASS**：`SHA256SUMS` 66/66 OK；`files/` 与工作区 66/66 SAME；恢复 dry-run 0 DIFF；MAC 链 BAD=0 | [`baseline_verify.log`](baseline_verify.log) |
| 3 | 基线恢复 dry-run（`baseline.py capture` 内） | **PASS**：66/66 SAME，目录级 `diff -r` 5/5 rc=0 | [`../../rollback/dir1_c0_20261128/DRYRUN.log`](../../rollback/dir1_c0_20261128/DRYRUN.log)、`_meta/dryrun_tree_diff.log` |
| 4 | 源码/构建零漂移检查（`find ... -newermt`） | **0 个** `src`+`test`+`tools`+`scripts` 文件变动；**0 个** 根 `CMakeLists.txt` 变动；**0 个** `build*/` 文件变动 | [`source_drift.log`](source_drift.log) |
| 5 | 元数据/计数 | 基线 66 文件 / 950495 字节；`tree_digest=6ef9cb4a…59b8`；12 个目录 | [`../../rollback/dir1_c0_20261128/_meta/keyfacts.tsv`](../../rollback/dir1_c0_20261128/_meta/keyfacts.tsv) |

## 3. C0 的关键结论（供 C1–C8 引用）

1. **SLO 22 条 + I1–I14 冻结**：写确认四条件（W1–W4）、RPO 分层（L0 本地多数派=0 / L2 归档=周期）、
   RTO 分层（选主实测 474 ms、重启恢复无固定 SLA）、读一致性三档 + lease 安全边界。
2. **崩溃矩阵 28 点**：P-1…P-6、F-1…F-6、S-1…S-5、I-1…I-7、A-1…A-4；
   当前覆盖：直接 ✅ 2 点、部分/间接 ⚠️ 18 点、无真崩 ❌ 3 点（P-1、F-1、I-4）。
3. **C0 新发现缺陷 G11**：`RaftNode::Query` 未回填 `QueryReply.read_index` →
   `bustub-sql-client` 的两步 follower 读退化为陈旧读（`min_apply_index=0`）。
   **修复不改 wire**（`QueryReply` 编解码已含该字段），列为 C3 第一优先。
4. **缺口 G1–G11 全部登记**（[`32`](../../../docs/整合/32_系统SLO与一致性契约.md) §9.2），
   分别归属 C2（G1）、C3（G2/G11）、C4（G5 测试侧）、C5（G4）、C6（G7）、C7（G3/G6/G8/G9/G10）。

## 4. 复现命令

```bash
cd /path/to/bustub-master
python3 scripts/lint_docs.py
python3 artifacts/rollback/dir1_c0_20261128/_meta/baseline.py verify
# 恢复 dry-run（不写工作区）
python3 artifacts/rollback/dir1_c0_20261128/_meta/baseline.py capture   # 会重建 files/ 并重跑 dry-run
python3 artifacts/rollback/dir1_c0_20261128/_meta/baseline.py seal     # MANIFEST/DRYRUN 变更后必须重跑
```

## 5. 边界与已知限制

- 本阶段**没有运行全量 CI**（C0 是只读文档/基线阶段，无源码改动；CI 全量在 C8 验收）。
  若需要确认"当前树仍可构建"，可在 C1 开始前跑一次 `bash scripts/linux/ci.sh --quick`（约数分钟，需 WSL）。
- 基线只覆盖方向一约定的 **66 个关键文件**，不是全仓快照；C1–C8 新增文件需按
  [`33`](../../../docs/整合/33_方向一正确性硬化方案.md) §4.4 清单删除后回滚。
- 本机 Git Bash 的 `sha256sum.exe`/`diff.exe` 为 winuxcmd 移植版，与 GNU 有行为差异；
  校验统一用 `_meta/baseline.py`（python），`SHA256SUMS` 仍保持 GNU 格式（详见 `DRYRUN.log` §4）。
