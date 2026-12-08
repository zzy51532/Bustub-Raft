# P2-4 回滚基线 MANIFEST — `artifacts/rollback/P2_4_20261202`

> **文档性质**：回滚基线说明（文件清单 + 校验 + 恢复手册），不是设计方案。
> **用途**：可读性 **P2（49c §5）P2-4 legacy `replicated_wal` 迁移**（L1–L4 + 默认翻 OFF）的回滚点。
> 本目录保存动手前 **32 个文件的逐字节只读副本**、`SHA256SUMS` / `FILELIST.tsv`，
> 以及 P2-4 过程证据（`_meta/evidence/`）与结论（[`REPORT.md`](REPORT.md)）。
> **边界**：P2-4 只做 **目录迁移 + CMake 编译开关 + `LogManager` 指针/桥接收口 +
> 默认翻转 + CI/文档同步**；**不改 wire 帧格式/协议版本、不改 disk 字节格式、
> 不改 `ReplicaServer` 61 兼容 API、不删/重写 35 个 legacy 用例**。
> **上游依据**：[`docs/整合/_drafts/49c_readability_p2.md`](../../../docs/整合/_drafts/49c_readability_p2.md) §5。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P2_4_20261202` |
| 对应阶段 | P2（49c）**P2-4 legacy 迁移（L1–L4 + 翻默认 OFF）**（2026-12-02，Asia/Shanghai） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 基线目录 | `artifacts/rollback/P2_4_20261202/` |
| 覆盖文件数 | **32 个**（见 §2） |
| 校验结果 | 副本自校验 **32/32 OK**（在基线根执行 `sha256sum -c SHA256SUMS`）；`cp -p` 保留 mtime |
| 版本控制 | 本仓库**无 `.git`**（`git rev-parse` 报 not a git repository），回滚完全依赖本目录副本 |
| 目录约定 | `files/` 镜像仓库相对路径，恢复时按相同相对路径拷回仓库根 |
| 一键回滚 | `bash artifacts/rollback/P2_4_20261202/_meta/rollback.sh --yes` |

## 2. 覆盖文件（32）

| # | 类别 | 文件 |
|---|---|---|
| 1–2 | 将迁移的 legacy 源 | `src/include/replication/replicated_wal.h`、`src/replication/replicated_wal.cpp` |
| 3–5 | `LogManager` / 端口 / 生产调用点 | `src/include/recovery/log_manager.h`、`src/recovery/log_manager.cpp`、`src/include/replication/replicated_log_port.h`、`src/concurrency/transaction_manager.cpp` |
| 6–8 | 构建面 | `CMakeLists.txt`、`src/CMakeLists.txt`、`test/CMakeLists.txt` |
| 9–13 | 门禁/CI | `scripts/linux/ci.sh`、`scripts/linux/check_layers.sh`、`scripts/linux/format_baseline.txt`、`scripts/linux/format_check.sh`、`scripts/readability/code_shape_baseline.json` |
| 14–21 | 8 个 legacy 测试 | `test/recovery/{compaction,election,idempotency,log_replication,partition,replication_concurrency,snapshot,wal_file}_test.cpp` |
| 22–28 | 当前态文档 | `README.md`、`HOW_TO_RUN.md`、`docs/代码阅读地图.md`、`docs/代码文件导读-功能串联.md`、`docs/bustub-replication-p0-p5-guide-zh.md`、`docs/整合/41_文件结构与数据流图.md`、`docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md` |
| 29–31 | 冻结门禁（只读，用于对比） | `scripts/linux/verify_dir1.sh`、`scripts/linux/verify_phase6.sh` |
| 32 | 当前态文档（补录） | `docs/代码演进对比-基础replication到当前.md`（改动前内容由 P2-4 两处替换反向重建，见 `_meta/evidence/docs/`） |

- P2-4 **新增**文件（回滚时删除）：`src/legacy/replication/replicated_wal.cpp`、
  `src/include/legacy/replication/replicated_wal.h`、`scripts/linux/build_nolegacy_check.sh`、
  `scripts/linux/ci_legacy.sh`。
- `files/` 里保留的是 **迁移前** 的旧路径副本；还原时按 `FILELIST.tsv` 的仓库相对路径写回。

## 3. 校验与恢复

```bash
# 1) 校验基线副本（在基线根执行；32/32 OK）
cd artifacts/rollback/P2_4_20261202 && sha256sum -c SHA256SUMS

# 2) 一键回滚（逐字节还原 + 删除 P2-4 新增文件/空目录 + 还原后 32/32 复核）
bash artifacts/rollback/P2_4_20261202/_meta/rollback.sh --yes

# 3) 回滚后清理构建缓存并重配（开关消失后必须重新 configure）
rm -rf build-nolegacy build-legacy
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
```

> 回滚只恢复源码/脚本/文档；`build-*` 目录是生成物，清理后重配即可。
> `_meta/evidence/` 下保存 P2-4 双构建与门禁日志，便于核对"回滚前后同源"。
