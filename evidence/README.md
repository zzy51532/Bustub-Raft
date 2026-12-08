# 证据摘要

本目录放**可读的验收摘要**；完整日志/回滚副本在私有仓库的 `artifacts/`（已纳入 Git）。

| 文件 | 内容 |
|---|---|
| `demo_5min_SUMMARY.md` | 5 分钟 demo 连续 3 次 `--ci` 验收 |
| `demo_full_SUMMARY.md` | 全功能 demo（5 幕 + SQL/Raft 专项） |
| `p0_final_SUMMARY.md` | P0 最终验证汇总 |
| `perf_summary.md` | 3 节点写延迟 / RTO 数据 |
| `P2_final_REPORT.md` | P2 最终全量验证报告 |

边界：单组 Raft、静态成员、真实 S3 未验证；完整日志与回滚现场见 `artifacts/`。
