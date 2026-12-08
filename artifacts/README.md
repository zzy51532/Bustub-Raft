# artifacts/

演示与验证产物。**报告/截图保留作证据；运行数据可清理。**

| 目录 | 内容 | 生成方式 |
|---|---|---|
| `showcase/` | `report.md`、`report-n1/n2/n5.md`、`report*.json`、6 张 `console-*.png` | `tools/showcase/showcase.py`（N=1/2/3/5 演示） |
| `showcase-d7/` | D7 收尾报告、`lincheck-history.txt`、`data/node*/` 原始数据 | `showcase.py --nodes 3 --scenario` |
| `showcase-lease/` | 开启 `--lease-read` 的 N=3 报告 | `showcase.py --nodes 3 --lease-read --scenario` |

约定：

- 新增演示放 `artifacts/showcase-<主题>/`；
- 报告统一用 `report.md` + `report.json`，截图用 `console-<场景>.png`；
- 不要在这里放源码/文档/构建产物。
