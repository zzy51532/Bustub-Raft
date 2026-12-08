# P2-0 / B0 回滚基线 MANIFEST — `artifacts/rollback/P2_B0_20261202`

> **文档性质**：回滚基线说明（文件清单 + 校验 + 恢复手册），不是设计方案。
> **用途**：可读性 **P2（49c）P2-0 预格式化**（49c §1.6）与 **B0 基线冻结**的回滚点。
> 本目录保存动手前 **15 个文件的逐字节只读副本**、`SHA256SUMS` / `FILELIST.tsv`，
> 以及 P2-0 全过程证据（`_meta/evidence/`）与结论（[`REPORT.md`](REPORT.md)）。
> **边界**：P2-0 只做 **clang-format 19.1.5 纯格式化**（8 个 debt 文件）+ 定向
> `format_baseline.txt` 8 条 debt→clean + `disk_format.sha256` 2 条格式化重基线；
> **不拆文件、不改逻辑、不做 P2-1/P2-2、不新增/修改任何测试断言**。
> **上游依据**：[`docs/整合/_drafts/49c_readability_p2.md`](../../../docs/整合/_drafts/49c_readability_p2.md) §1.6 / §0.1 B0。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P2_B0_20261202` |
| 对应阶段 | P2（49c）**B0 基线冻结 + P2-0 预格式化**（2026-12-02，Asia/Shanghai） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 基线目录 | `artifacts/rollback/P2_B0_20261202/` |
| 覆盖文件数 | **15 个**（见 §2；`tcp_transport.h`/`raft_node.h` 已含在 8 个 debt 文件内，不重复计） |
| 校验结果 | 副本自校验 **15/15 OK**（在基线根执行 `sha256sum -c SHA256SUMS`）；`cp -p` 保留 mtime |
| 版本控制 | 本仓库**无 `.git`**（`git rev-parse` 报 not a git repository），回滚完全依赖本目录副本 |
| 目录约定 | `files/` 镜像仓库相对路径，恢复时按相同相对路径拷回仓库根 |

## 2. 覆盖文件（15）

### 2.1 P2-0 格式化的 8 个 debt 文件（9 条中的 8；`raft_node.cpp`/`tcp_transport.cpp` 已由 P1-S0b 处理，不在本批）

| # | 文件 | P2-0 前状态 | 行数(before→after) |
|---|---|---|---|
| 1 | `src/include/replication/raft_node.h` | debt（且 P1-4 既有 format 红） | 889 → 891 |
| 2 | `src/include/replication/tcp_transport.h` | debt（且既有红；61 API 冻结头） | 627 → 641 |
| 3 | `src/include/replication/readiness.h` | debt（且既有红） | 96 → 96 |
| 4 | `src/include/replication/snapshot_store.h` | debt（且既有红；disk 25） | 178 → 178 |
| 5 | `src/replication/snapshot_store.cpp` | debt（disk 25） | 766 → 766 |
| 6 | `src/include/replication/replicated_wal.h` | debt | 363 → 364 |
| 7 | `test/replica/term_vote_lease_safety_test.cpp` | debt | 874 → 874 |
| 8 | `test/replica/replica_app_test.cpp` | debt | 1019 → 1021 |

### 2.2 门禁/构建基线（7）

| # | 文件 | 说明 |
|---|---|---|
| 9 | `scripts/linux/format_baseline.txt` | format ratchet 基线（170 条：81 clean / 89 debt） |
| 10 | `CMakeLists.txt` | 根 CMake（B0 冻结；P2-0 未改） |
| 11 | `src/CMakeLists.txt` | 复制层源列表（B0 冻结；P2-0 未改） |
| 12 | `src/replication/CMakeLists.txt` | 复制层对象库（B0 冻结；P2-0 未改） |
| 13 | `src/bustub_replica/CMakeLists.txt` | 副本层（B0 冻结；P2-0 未改） |
| 14 | `test/CMakeLists.txt` | 测试 target（B0 冻结；P2-0 未改） |
| 15 | `artifacts/ci/p5_s1_baseline/disk_format.sha256` | Phase 5 disk 25 冻结哈希（P2-0 对其中 2 条做**格式化重基线**，见 §3.3） |

> 说明：`FILELIST.tsv` 的 mtime 为副本保留的原始 mtime；`scripts/linux/format_baseline.txt`
> 与 `artifacts/ci/p5_s1_baseline/disk_format.sha256` 的 before 版本同时保存在
> `files/`（回滚用）与 `_meta/`、`artifacts/ci/p2_0_20261202/`（对照用）。

## 3. P2-0 对基线的三处定向更新（本批唯一写面）

1. **8 个 debt 文件格式化**（`clang-format 19.1.5`，见 REPORT §2/§3）；
2. **`format_baseline.txt` 定向 8 条 debt→clean**（debt 89→81，170 条总数不变；
   只改第 46/50/52/58/63/94/150/166 行，其余 162 行逐字节不动；
   未执行 `format_check.sh --update-baseline` 全量重写）；
3. **`disk_format.sha256` 定向 2 条格式化重基线**（`snapshot_store.h`/`.cpp` 纯格式化导致
   文件字节变化；沿用 P0 `readability_p0_20261202` 与 C2/C3/C4/P7-P2a 的既有重基线做法，
   只改这 2 条哈希 + 追加 4 行说明，其余 23 条逐字节不动）。
   证据：`artifacts/ci/p2_0_20261202/`（before/after/diff/REPORT）。

## 4. 目录结构

```text
artifacts/rollback/P2_B0_20261202/
├── MANIFEST.md                 # 本文件：基线信息 + 文件清单 + 恢复手册
├── REPORT.md                   # P2-0 总报告（格式化/等价性/门禁/CI/剩余风险）
├── SHA256SUMS                  # 15 个副本的 sha256（基线根执行 sha256sum -c 校验）
├── FILELIST.tsv                # path / bytes / mtime / sha256 清单（15 行 + 表头）
├── files/                      # 15 个文件的逐字节副本（镜像仓库相对路径）
│   ├── src/include/replication/...
│   ├── src/replication/...
│   ├── test/replica/...
│   ├── scripts/linux/format_baseline.txt
│   ├── CMakeLists.txt / src/CMakeLists.txt / src/replication/CMakeLists.txt
│   ├── src/bustub_replica/CMakeLists.txt / test/CMakeLists.txt
│   └── artifacts/ci/p5_s1_baseline/disk_format.sha256
└── _meta/
    ├── rollback.sh             # 一键回滚（--yes）：校验 → 还原 15 文件 → 复核 sha256
    ├── update_baseline_8.py    # format_baseline 定向 8 条 debt→clean（--check/--apply/--restore）
    ├── rebaseline_disk_format.py # disk_format 定向 2 条重基线（--check/--apply，保留 CRLF）
    ├── check_pure_format.py    # 纯格式自证（code token 流/注释词/include 集合/61 API）
    ├── make_evidence_summary.py # 生成本目录 evidence 的汇总表
    ├── format_baseline.before.txt # format_baseline 的更新前副本（update 脚本 --restore 用）
    └── evidence/               # 全部原始证据（见 REPORT §7）
```

## 5. 回滚方式

```bash
# 1) 还原 15 个基线文件（自动校验副本与还原后 sha256）
bash artifacts/rollback/P2_B0_20261202/_meta/rollback.sh --yes

# 2) 复核门禁回到 P2-0 前状态（预期：format 全 scope 仍有 14 个既有红；两个 static 门禁 PASS）
bash scripts/linux/format_check.sh                      # rc=1（14 个 P1-4 既有红）
bash scripts/linux/verify_dir1.sh --static-only         # PASS 6/0
bash scripts/linux/verify_phase6.sh --static-only       # PASS
```

- P2-0 **不改 CMake/源码逻辑**，回滚后**不需要 reconfigure**；但已构建的 `build-linux`
  产物会按头文件时间戳自愈（建议回滚后 `cmake --build build-linux` 或直接 `ci.sh --quick`）。
- 若只想撤销 `disk_format.sha256` 的 2 条格式化重基线：
  `cp -p artifacts/ci/p2_0_20261202/disk_format.sha256.before artifacts/ci/p5_s1_baseline/disk_format.sha256`。
- 若只想撤销 `format_baseline.txt`：
  `python3 artifacts/rollback/P2_B0_20261202/_meta/update_baseline_8.py --restore`。
