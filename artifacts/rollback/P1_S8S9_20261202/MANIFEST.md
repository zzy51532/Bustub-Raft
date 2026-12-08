# P1-S8/S9 回滚基线（2026-12-02）

- 基线含义：**P1-S7 after 工作区**（S8/S9 动手前的 12 个文件快照）。
- 覆盖范围：S8/S9 会改动的全部文件（12 个）——2 个源码/构建文件 + 9 个文档/脚本 + 1 个新增文档的"基线不存在"占位说明。
- 文件清单：[`FILELIST.tsv`](FILELIST.tsv)；校验收据：[`SHA256SUMS`](SHA256SUMS)（12/12）。
- 其中 `scripts/linux/format_baseline.txt` 是**零改动保护副本**（S8 未触发 `--update-baseline`，哈希与基线一致）；其余 11 个为 S8/S9 实际改动文件。
- 说明：`docs/README.md` 的 before 副本由 S9 编辑前的原文按编辑记录反向重建（54 行，与 48b 方案记载的"docs/README.md 54 行"一致）。
- `docs/整合/50_P1代码拆分完成报告.md` 是 S9 新增，基线中**不存在**（回滚时删除）。
- 回滚方式：`bash _meta/rollback.sh --yes` → 还原 12 文件 + 删除 50 报告 → `sha256sum -c` → reconfigure（CMake 源列表/注释已回退）→ 重新构建 → `ci.sh --quick`。
- 本次 S8/S9 的逐项证据：`_meta/evidence/`（构建/测试/门禁/CI/Windows/等价性）、`REPORT.md`（总报告）。
